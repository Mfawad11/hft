#!/usr/bin/env python3
"""Download Bybit public L2 + trade archives and convert them to event logs.

Idempotent: finished symbol-days are skipped, raw files are deleted after conversion, and every
conversion's statistics plus source checksums go to data/manifest.jsonl.

  scripts/fetch_data.py --start 2026-11-25 --days 20
"""
import argparse, datetime as dt, gzip, hashlib, json, pathlib, shutil, subprocess, sys, time, urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
CONVERT = ROOT / "build-main/convert"  # make build
OB = "https://quote-saver.bycsi.com/orderbook/linear/{s}/{d}_{s}_ob200.data.zip"
TR = "https://public.bybit.com/trading/{s}/{s}{d}.csv.gz"
API = "https://api.bybit.com/v5/market"
# What to keep per symbol. BTC is a signal source, not a traded instrument: its trade prints (about two
# million a day, spread 0.02 bps) carry the price, and its order book archive is 300 to 400 MB a day.
UNIVERSE = {"ADAUSDT": "full", "DOGEUSDT": "full", "BTCUSDT": "trades"}  # or "bbo"


def fetch(url: str, dst: pathlib.Path) -> str:
    for attempt in range(5):
        try:
            h = hashlib.sha256()
            with urllib.request.urlopen(url, timeout=60) as r, open(dst, "wb") as f:
                want = int(r.headers.get("content-length", 0))
                while chunk := r.read(1 << 20):
                    f.write(chunk); h.update(chunk)
            if want and dst.stat().st_size != want:
                raise IOError("short read")
            return h.hexdigest()
        except Exception as e:  # network errors are expected; retry with backoff, then fail loudly
            print(f"retry {attempt} {url}: {e}", file=sys.stderr); time.sleep(2 ** attempt)
    raise RuntimeError(f"giving up on {url}")


def api(path: str) -> dict:
    with urllib.request.urlopen(f"{API}/{path}", timeout=30) as r:
        j = json.load(r)
    if j["retCode"] != 0:
        raise RuntimeError(j["retMsg"])
    return j["result"]


def funding(sym: str, t0: dt.date, days: int) -> None:
    a = int(dt.datetime(t0.year, t0.month, t0.day, tzinfo=dt.timezone.utc).timestamp() * 1000)
    rows = api(f"funding/history?category=linear&symbol={sym}&startTime={a}&endTime={a + days * 86400000}&limit=200")["list"]
    out = ROOT / "data" / f"funding_{sym}.csv"
    with open(out, "w") as f:
        for r in sorted(rows, key=lambda r: int(r["fundingRateTimestamp"])):
            f.write(f"{int(r['fundingRateTimestamp']) * 1_000_000},{r['fundingRate']}\n")


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--start", required=True); p.add_argument("--days", type=int, required=True)
    p.add_argument("--symbols", default=",".join(UNIVERSE))
    a = p.parse_args()
    t0 = dt.date.fromisoformat(a.start)
    raw, ev = ROOT / "data/raw", ROOT / "data/events"
    raw.mkdir(parents=True, exist_ok=True); ev.mkdir(parents=True, exist_ok=True)
    syms = a.symbols.split(",")
    spec = {}
    for s in syms:
        i = api(f"instruments-info?category=linear&symbol={s}")["list"][0]
        spec[s] = (i["priceFilter"]["tickSize"], i["lotSizeFilter"]["qtyStep"])
        funding(s, t0, a.days)
    for k in range(a.days):
        d = (t0 + dt.timedelta(days=k)).isoformat()
        for s in syms:
            out = ev / f"{s}_{d}.evt"
            if out.exists():
                continue
            z, g, c = raw / f"{s}_{d}.zip", raw / f"{s}_{d}.csv.gz", raw / f"{s}_{d}.csv"
            keep = UNIVERSE.get(s, "full")
            sha = {"trades": fetch(TR.format(s=s, d=d), g)}
            if keep != "trades":
                sha["book"] = fetch(OB.format(s=s, d=d), z)
            with gzip.open(g, "rb") as fi, open(c, "wb") as fo:
                shutil.copyfileobj(fi, fo)
            cmd = [str(CONVERT), s, *spec[s], str(c), str(out)] + ([] if keep == "full" else [f"--{keep}-only"])
            if keep == "trades":
                r, unzip_status = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True), 0
            else:
                up = subprocess.Popen(["unzip", "-p", str(z)], stdout=subprocess.PIPE)
                r = subprocess.run(cmd, stdin=up.stdout, capture_output=True, text=True)
                up.stdout.close()
                unzip_status = up.wait()
            if unzip_status != 0 or r.returncode != 0:
                out.unlink(missing_ok=True)
                raise RuntimeError(f"convert failed {s} {d}: {r.stderr}")
            with open(ROOT / "data/manifest.jsonl", "a") as f:
                f.write(json.dumps({"date": d, "tick": spec[s][0], "lot": spec[s][1], "sha256": sha, **json.loads(r.stdout)}) + "\n")
            for x in (z, g, c):
                x.unlink(missing_ok=True)
            print("done", s, d, r.stdout.strip(), flush=True)


if __name__ == "__main__":
    main()
