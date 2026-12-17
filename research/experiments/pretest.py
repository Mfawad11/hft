"""Section 1.6 pre-test (training days): Dayri-Rosenbaum implicit spread eta = N_c / (2 N_a).

N_c and N_a count one-tick changes of the last traded price (RPI prints excluded) that continue or reverse
the previous change. Average passive making can pay only if eta < 1/2 - maker_fee / spread.
"""
import numpy as np

from research.data import EventLog
from research.experiments import common as C

MAKER_BPS = 2.0


def eta(symbol: str, days: list[str]) -> dict:
    nc = na = 0
    spread_bps = []
    for d in days:
        log = EventLog(C.ROOT / f"data/events/{symbol}_{d}.evt")
        t = log.trades()
        px = t.px[~t.rpi].astype(np.int64)
        ch = np.diff(px)
        ch = ch[ch != 0]
        one = np.abs(ch) == 1
        prev, cur = ch[:-1], ch[1:]
        both = one[:-1] & one[1:]
        nc += int((both & (np.sign(prev) == np.sign(cur))).sum())
        na += int((both & (np.sign(prev) != np.sign(cur))).sum())
        b = log.bbo()
        ok = b.bid_px > 0
        bid, ask = b.bid_px[ok].astype(float), b.ask_px[ok].astype(float)
        spread_bps.append(np.median((ask - bid) / ((ask + bid) / 2) * 1e4))
    e = nc / (2 * na)
    alpha = float(np.median(spread_bps))
    bound = 0.5 - MAKER_BPS / alpha
    return {"N_c": nc, "N_a": na, "eta": e, "spread_bps": alpha, "bound": bound, "passive_can_pay": bool(e < bound)}


if __name__ == "__main__":
    out = {s: eta(s, C.TRAIN) for s in ("ADAUSDT", "DOGEUSDT")}
    print(out)
    C.save("pretest_eta", out)
