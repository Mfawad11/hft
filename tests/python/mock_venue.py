#!/usr/bin/env python3
"""Local stand-in for the Bybit v5 protocol, used by tests/cpp/test_bybit_gateway.cpp and test_net.cpp.

It is an independent implementation (own signature check, own validation of every field), so agreement
with the C++ client is evidence about the documented protocol. It is NOT evidence about the real
venue's undocumented behaviour.

Prints one JSON line with its ports, then serves until stdin closes. Order behaviour is selected by
quantity, so a test needs no control channel:

  10 rests            11 refused: no margin        12 post-only would cross
  20 fills 8 + 12     21 fills 8, sent twice       30 rests, link drops, 4 fill while we are away
  40 live, reply lost 41 request lost              50 "internal error" although the order is live
  60 rests, then a manual trade of 7 happens       70 IOC: 3 fill, rest cancelled
  80 cancel loses the race against a full fill     90 unreadable execution message, then history is fine

Public stream scenarios are selected by ?scenario= in the URL: normal, gap, drop, burst, malformed,
silent, reject, fragmented, trades.
"""
import argparse, asyncio, hashlib, hmac, itertools, json, logging, re, ssl, sys, time, uuid
from decimal import Decimal
from urllib.parse import parse_qs, urlsplit

from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

KEY, SECRET = "testKey0123456789", "testSecretABCDEFGHIJKLMNOP"
TICK = {"ADAUSDT": Decimal("0.0001"), "DOGEUSDT": Decimal("0.00001")}
MAKER_BPS, TAKER_BPS = Decimal("2"), Decimal("5.5")


def now_ms() -> int:
    return time.time_ns() // 1_000_000


def sign(msg: str) -> str:
    return hmac.new(SECRET.encode(), msg.encode(), hashlib.sha256).hexdigest()


class Venue:
    def __init__(self):
        self.orders, self.position, self.execs = {}, {s: Decimal(0) for s in TICK}, []
        self.req_ids, self.links = set(), set()
        self.private, self.trade = set(), set()
        self.seq = itertools.count(1000)
        self.last_seq = {s: 0 for s in TICK}
        self.position_reads = 0
        self.wobble = 1  # the first paired position read is inconsistent on purpose
        self.violations = []

    # --- state changes -------------------------------------------------------------------------
    def order_msg(self, o, **kw):
        base = {"category": "linear", "symbol": o["symbol"], "orderId": o["orderId"], "orderLinkId": o["link"], "side": o["side"],
                "orderType": "Limit", "price": o["price"], "qty": str(o["qty"]), "timeInForce": o["tif"], "orderStatus": o["status"],
                "cancelType": "UNKNOWN", "rejectReason": "EC_NoError", "leavesQty": str(o["qty"] - o["cum"]), "cumExecQty": str(o["cum"]),
                "positionIdx": 0, "reduceOnly": o["reduce"], "createdTime": str(now_ms()), "updatedTime": str(now_ms())}
        base.update(kw)
        return {"id": str(uuid.uuid4()), "topic": "order.linear", "creationTime": now_ms(), "data": [base]}

    def fill(self, o, qty, maker=True, link=None):
        o["cum"] += qty
        signed = qty if o["side"] == "Buy" else -qty
        self.position[o["symbol"]] += signed
        seq = self.last_seq[o["symbol"]] = next(self.seq)
        value = qty * Decimal(o["price"])
        e = {"category": "linear", "symbol": o["symbol"], "orderId": o["orderId"], "orderLinkId": o["link"] if link is None else link,
             "side": o["side"], "orderPrice": o["price"], "orderQty": str(o["qty"]), "leavesQty": str(o["qty"] - o["cum"]),
             "execType": "Trade", "execId": str(uuid.uuid4()), "execPrice": o["price"], "execQty": str(qty), "execValue": str(value),
             "execFee": str(value * (MAKER_BPS if maker else TAKER_BPS) / Decimal(10000)), "feeRate": "0.0002", "isMaker": maker,
             "execTime": str(now_ms()), "seq": seq, "extraFees": ""}
        self.execs.append(e)
        if o["cum"] == o["qty"]:
            o["status"] = "Filled"
        elif o["status"] == "New":
            o["status"] = "PartiallyFilled"
        return {"id": str(uuid.uuid4()), "topic": "execution.linear", "creationTime": now_ms(), "data": [e]}

    async def publish(self, *msgs):
        for m in msgs:
            for ws in list(self.private):
                try:
                    await ws.send(json.dumps(m))
                except ConnectionClosed:  # a client that has left must not take down the sender's connection
                    self.private.discard(ws)

    def open_orders(self):
        return [o for o in self.orders.values() if o["status"] in ("New", "PartiallyFilled")]

    async def drop_links(self):
        for ws in list(self.private | self.trade):
            ws.transport.abort()  # no close handshake: what a dead link looks like
        self.private.clear(); self.trade.clear()


V = Venue()


# --- order entry socket --------------------------------------------------------------------------
def check_auth(m) -> bool:
    key, expires, sig = m["args"]
    return key == KEY and expires > now_ms() and hmac.compare_digest(sig, sign(f"GET/realtime{expires}"))


async def trade_socket(ws):
    authed = False
    async for raw in ws:
        m = json.loads(raw)
        op = m["op"]
        if op == "ping":
            await ws.send(json.dumps({"retCode": 0, "retMsg": "OK", "op": "pong", "data": [str(now_ms())], "connId": "c"}))
            continue
        if op == "auth":
            authed = check_auth(m)
            await ws.send(json.dumps({"retCode": 0 if authed else 10004, "retMsg": "OK" if authed else f"error sign! origin_string[{m['args'][0]}]", "op": "auth", "connId": "c"}))
            if authed:
                V.trade.add(ws)
            continue

        async def reply(code=0, msg="OK", data=None):
            await ws.send(json.dumps({"reqId": m["reqId"], "retCode": code, "retMsg": msg, "op": op, "data": data or {}, "retExtInfo": {},
                                      "header": {"X-Bapi-Limit": "10", "X-Bapi-Limit-Status": "9", "Timenow": str(now_ms())}, "connId": "c"}))

        if not authed:
            await reply(10003, "not authenticated"); continue
        ts, window = int(m["header"]["X-BAPI-TIMESTAMP"]), int(m["header"]["X-BAPI-RECV-WINDOW"])
        if not (now_ms() - window <= ts < now_ms() + 1000):
            await reply(10002, "The request time exceeds the time window range."); continue
        if m["reqId"] in V.req_ids or len(m["reqId"]) > 36:
            V.violations.append("reqId " + m["reqId"]); await reply(20006, "reqId is duplicated"); continue
        V.req_ids.add(m["reqId"])
        a, = m["args"]
        if op == "order.create":
            await create(a, reply)
        elif op == "order.cancel":
            await cancel(a, reply)
        else:
            await reply(10404, "op type is not found")


async def create(a, reply):
    ok = (a["category"] == "linear" and a["symbol"] in TICK and a["side"] in ("Buy", "Sell") and a["orderType"] == "Limit"
          and re.fullmatch(r"\d+(\.\d+)?", a["price"]) and re.fullmatch(r"[1-9]\d*", a["qty"]) and Decimal(a["price"]) % TICK[a["symbol"]] == 0
          and a["timeInForce"] in ("PostOnly", "GTC", "IOC", "FOK") and re.fullmatch(r"\d{1,36}", a["orderLinkId"])
          and isinstance(a["reduceOnly"], bool) and a["positionIdx"] == 0 and a["smpType"] == "CancelTaker")
    if not ok:
        V.violations.append("bad create " + json.dumps(a)); await reply(10001, "params error"); return
    if a["orderLinkId"] in V.links:
        await reply(110072, "OrderLinkedID is duplicate"); return
    qty = int(a["qty"])
    if qty == 41:
        return
    V.links.add(a["orderLinkId"])
    if qty == 11:
        await reply(110007, "ab not enough for new order"); return
    o = {"symbol": a["symbol"], "orderId": str(uuid.uuid4()), "link": a["orderLinkId"], "side": a["side"], "price": a["price"],
         "qty": Decimal(qty), "cum": Decimal(0), "tif": a["timeInForce"], "status": "New", "reduce": a["reduceOnly"]}
    V.orders[o["link"]] = o
    if qty == 40:
        return
    if qty == 50:
        await reply(10016, "Internal server error"); return
    await reply(data={"orderId": o["orderId"], "orderLinkId": o["link"]})
    if qty == 12:
        o["status"] = "Cancelled"
        await V.publish(V.order_msg(o, rejectReason="EC_PostOnlyWillTakeLiquidity", leavesQty="0")); return
    if qty == 70:
        f = V.fill(o, Decimal(3), maker=False)
        o["status"] = "Cancelled"
        await V.publish(f, V.order_msg(o, rejectReason="EC_NoImmediateQtyToFill", leavesQty="0")); return
    await V.publish(V.order_msg(o))
    if qty == 20:
        f = V.fill(o, Decimal(8))
        await V.publish(f, V.order_msg(o))
        f = V.fill(o, Decimal(12))
        await V.publish(V.order_msg(o), f)  # the order stream may overtake the execution stream
    elif qty == 21:
        f = V.fill(o, Decimal(8))
        await V.publish(f, f)
    elif qty == 30:
        await asyncio.sleep(0.05)
        await V.drop_links()
        V.fill(o, Decimal(4))
    elif qty == 60:
        manual = dict(o, link="", orderId=str(uuid.uuid4()), qty=Decimal(7), cum=Decimal(0), side="Sell", status="New")
        await V.publish(V.order_msg(manual), V.fill(manual, Decimal(7), maker=False))
    elif qty == 90:
        good = V.fill(o, Decimal(5))
        bad = json.loads(json.dumps(good)); del bad["data"][0]["execPrice"]
        await V.publish(bad)


async def cancel(a, reply):
    o = V.orders.get(a["orderLinkId"])
    if not o or o["symbol"] != a["symbol"]:
        await reply(110001, "order not exists or too late to cancel"); return
    if o["status"] not in ("New", "PartiallyFilled"):
        await reply(110001, "order not exists or too late to cancel"); return
    await reply(data={"orderId": o["orderId"], "orderLinkId": o["link"]})
    if o["qty"] == 80:
        f = V.fill(o, o["qty"])
        await V.publish(f, V.order_msg(o), V.order_msg(o, cancelType="CancelByUser", rejectReason="EC_OrigClOrdIDDoesNotExist")); return
    o["status"] = "Cancelled"
    await V.publish(V.order_msg(o, cancelType="CancelByUser", rejectReason="EC_PerCancelRequest", leavesQty="0"))


# --- private stream ------------------------------------------------------------------------------
async def private_socket(ws):
    authed = False
    async for raw in ws:
        m = json.loads(raw)
        if m["op"] == "ping":
            await ws.send(json.dumps({"req_id": "", "op": "pong", "args": [str(now_ms())], "conn_id": "p"}))
        elif m["op"] == "auth":
            authed = check_auth(m)
            await ws.send(json.dumps({"success": authed, "ret_msg": "" if authed else f"Params Error {m['args'][0]}", "op": "auth", "conn_id": "p"}))
        elif m["op"] == "subscribe":
            ok = authed and set(m["args"]) == {"order.linear", "execution.linear"}
            await ws.send(json.dumps({"success": ok, "ret_msg": "", "op": "subscribe", "conn_id": "p"}))
            if ok:
                V.private.add(ws)


# --- public stream -------------------------------------------------------------------------------
class Book:
    """Best bid quantity always equals the update id, so a client can check every single message."""
    def __init__(self, sym):
        self.sym, self.u = sym, 1000

    def snapshot(self, topic):
        t = now_ms()
        return json.dumps({"topic": topic, "type": "snapshot", "ts": t, "data": {"s": self.sym, "b": [["0.1200", str(self.u)], ["0.1199", "7"]],
                           "a": [["0.1201", "9"]], "u": self.u, "seq": self.u * 10}, "cts": t}, separators=(",", ":"))

    def delta(self, topic):
        self.u += 1
        t = now_ms()
        return json.dumps({"topic": topic, "type": "delta", "ts": t, "data": {"s": self.sym, "b": [["0.1200", str(self.u)]], "a": [["0.1205", str(self.u % 3)]],
                           "u": self.u, "seq": self.u * 10}, "cts": t}, separators=(",", ":"))


dropped_once = set()


def trades(sym, n):
    t = now_ms()
    return json.dumps({"topic": f"publicTrade.{sym}", "type": "snapshot", "ts": t, "data": [
        {"T": t, "s": sym, "S": "Sell" if i % 2 else "Buy", "v": str(i + 1), "p": "0.1201", "L": "PlusTick", "i": str(uuid.uuid4()), "BT": False,
         "RPI": i % 5 == 0, "seq": i} for i in range(n)]}, separators=(",", ":"))


async def public_socket(ws, scenario):
    books, topics, subs = {}, {}, 0

    async def pump(topic, sym, fresh):
        book = books.setdefault(sym, Book(sym))
        send = ws.send
        if scenario == "fragmented":
            async def send(text):
                third = len(text) // 3
                await ws.ping()
                await ws.send([text[:third], text[third:2 * third], text[2 * third:]])
        if not fresh:
            book.u -= 3  # the real venue's re-subscription snapshot can be older than deltas already sent
        await send(book.snapshot(topic))
        if scenario == "silent":
            return
        if scenario == "trades":
            await send(trades(sym, 300))
        for i in itertools.count():
            if fresh and i == 20:
                if scenario == "gap":
                    book.u += 1
                elif scenario == "drop" and sym not in dropped_once:
                    dropped_once.add(sym); ws.transport.abort(); return
                elif scenario == "malformed" and "m" not in dropped_once:
                    dropped_once.add("m"); await ws.send('{"topic":"' + topic + '","type":"delta","ts":1,"data":{"s":"' + sym + '","b":[["0.12"]]'); return
                elif scenario == "burst":
                    for _ in range(3000):
                        await send(book.delta(topic))
            await send(book.delta(topic))
            await asyncio.sleep(0.002)

    try:
        async for raw in ws:
            m = json.loads(raw)
            if m["op"] == "ping":
                if scenario != "silent":
                    await ws.send(json.dumps({"success": True, "ret_msg": "pong", "conn_id": "x", "req_id": m.get("req_id", ""), "op": "ping"}))
                continue
            if m["op"] == "subscribe" and scenario == "reject":
                await ws.send(json.dumps({"success": False, "ret_msg": "error:handler not found", "conn_id": "x", "op": "subscribe"})); continue
            await ws.send(json.dumps({"success": True, "ret_msg": "", "conn_id": "x", "req_id": m.get("req_id", ""), "op": m["op"]}))
            for t in m["args"]:
                if not t.startswith("orderbook."):
                    continue
                if m["op"] == "unsubscribe":
                    topics.pop(t).cancel()
                else:
                    if t in topics:
                        V.violations.append("double subscribe " + t)
                    topics[t] = asyncio.create_task(pump(t, t.split(".")[-1], subs == 0))
            if m["op"] == "subscribe":
                subs += 1
    finally:
        for t in topics.values():
            t.cancel()


async def route(ws):
    u = urlsplit(ws.request.path)
    if u.path == "/v5/trade":
        await trade_socket(ws)
    elif u.path == "/v5/private":
        await private_socket(ws)
    elif u.path == "/v5/public/linear":
        await public_socket(ws, parse_qs(u.query).get("scenario", ["normal"])[0])
    elif u.path == "/echo":
        async for m in ws:
            await ws.send(m)


# --- REST ----------------------------------------------------------------------------------------
def rest(method, target, headers, body):
    u = urlsplit(target)
    if u.path == "/v5/market/time":
        n = time.time_ns() + 250_000_000  # venue clock runs 250 ms ahead on this endpoint
        return 0, "OK", {"timeSecond": str(n // 10**9), "timeNano": str(n)}
    if u.path == "/_violations":
        return 0, "OK", {"list": V.violations}
    payload = u.query if method == "GET" else body
    ts, win = headers.get("x-bapi-timestamp", "0"), headers.get("x-bapi-recv-window", "0")
    if headers.get("x-bapi-api-key") != KEY or headers.get("x-bapi-sign") != sign(ts + KEY + win + payload):
        return 10004, f"error sign! origin_string[{ts}{headers.get('x-bapi-api-key')}{win}{payload}]", {}
    if not (now_ms() - int(win) <= int(ts) < now_ms() + 1000):
        return 10002, "time window", {}
    q = {k: v[0] for k, v in parse_qs(payload).items()} if method == "GET" else json.loads(body)

    def page(rows, size):  # small pages so that clients must follow cursors; the cursor is pre-encoded like the venue's
        m = re.search(r"cursor=p%3D(\d+)", payload)
        at = int(m.group(1)) if m else 0
        return {"list": rows[at:at + size], "nextPageCursor": f"p%3D{at + size}" if at + size < len(rows) else "", "category": "linear"}

    if u.path == "/v5/order/realtime":
        return 0, "OK", page([V.order_msg(o)["data"][0] for o in V.open_orders()], 2)
    if u.path == "/v5/position/list":
        V.position_reads += 1
        if V.position_reads == 2 and V.wobble:
            V.last_seq["ADAUSDT"] += 1  # looks like a fill between the two reads: the client must retry
        return 0, "OK", page([{"positionIdx": 0, "symbol": s, "side": "Buy" if p > 0 else "Sell", "size": str(abs(p)), "seq": V.last_seq[s]}
                              for s, p in V.position.items() if p], 200)
    if u.path == "/v5/execution/list":
        rows = [e for e in V.execs if int(e["execTime"]) >= int(q["startTime"])]
        funding = {"symbol": "ADAUSDT", "execType": "Funding", "execId": "f", "execFee": "0.01", "execTime": str(now_ms())}
        return 0, "OK", page([funding] + rows[::-1], 2)
    if u.path == "/v5/order/cancel-all":
        hit = [o for o in V.open_orders() if o["symbol"] == q["symbol"]]
        for o in hit:
            o["status"] = "Cancelled"
            asyncio.get_running_loop().create_task(V.publish(V.order_msg(o, cancelType="CancelByUser", leavesQty="0")))
        return 0, "OK", {"list": [{"orderId": o["orderId"], "orderLinkId": o["link"]} for o in hit], "success": "1"}
    return 10017, "Route not found.", {}


async def http(reader, writer):
    count = 0
    try:
        while line := await reader.readline():
            method, target, _ = line.decode().split()
            headers = {}
            while (h := (await reader.readline()).decode().strip()):
                k, v = h.split(":", 1); headers[k.lower()] = v.strip()
            body = (await reader.readexactly(int(headers.get("content-length", 0)))).decode()
            code, msg, result = rest(method, target, headers, body)
            out = json.dumps({"retCode": code, "retMsg": msg, "result": result, "retExtInfo": {}, "time": now_ms()}).encode()
            count += 1
            if count % 2:  # alternate between the two framings clients must support
                writer.write(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(out) + out)
            else:
                cut = len(out) // 2
                writer.write(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + b"".join(b"%x\r\n%s\r\n" % (len(c), c) for c in (out[:cut], out[cut:])) + b"0\r\n\r\n")
            await writer.drain()
            if count == 5:  # servers drop idle keep-alive connections without notice
                break
    except (ConnectionError, asyncio.IncompleteReadError):
        pass
    finally:
        writer.close()


async def main():
    logging.getLogger("websockets").setLevel(logging.CRITICAL)  # dropped links are the point of many tests
    p = argparse.ArgumentParser()
    p.add_argument("--tls", nargs=2, metavar=("CERT", "KEY"))
    a = p.parse_args()
    ctx = None
    if a.tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(*a.tls)
    async with serve(route, "127.0.0.1", 0, ssl=ctx, ping_interval=None, max_size=2**22) as ws, await asyncio.start_server(http, "127.0.0.1", 0) as h:
        print(json.dumps({"ws": ws.sockets[0].getsockname()[1], "http": h.sockets[0].getsockname()[1]}), flush=True)
        await asyncio.get_running_loop().run_in_executor(None, sys.stdin.read)  # parent gone: stop


if __name__ == "__main__":
    asyncio.run(main())
