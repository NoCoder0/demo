"""Validate paired runs, export individual event times, and print payload rates."""
import csv
import math
from pathlib import Path
import statistics
import sys

PAYLOAD = 8192 * 656
MODES = {"hcomm": 2, "hccp": 2, "hcomm_each": 1, "hccp_ub": 1, "hccp_defer": 1}


def collect(directory, count):
    pair = None
    for mode, rounds in MODES.items():
        for cores in (1, 2):
            for run in range(1, rounds + 1):
                log = directory / f"{mode}-{cores}-{run}.log"
                lines = log.read_text().splitlines()
                eids = [line for line in lines if line.startswith("[BENCH] EID0=")]
                if len(eids) != 1 or (pair is not None and pair != eids[0]):
                    raise ValueError(f"Missing or different endpoint pair in {log}")
                pair = eids[0]
                rows = [line.split(",") for line in lines if line.startswith("SAMPLE,")]
                if len(rows) != count or not lines[-1].startswith("[PASS]"):
                    raise ValueError(f"Incomplete run in {log}")
                for seq, (_, path, n, idx, value) in enumerate(rows, 1):
                    us = float(value)
                    if (not mode.startswith(path) or int(n) != cores or int(idx) != seq
                            or not math.isfinite(us) or us <= 0):
                        raise ValueError(f"Invalid sample in {log}")
                    yield mode, cores, run, seq, us, PAYLOAD / (1000 * us)


def main(directory, count):
    rows = list(collect(directory, count))
    with (directory / "samples.csv").open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(["path", "cores", "run", "sample", "device_us", "payload_GB_s"])
        writer.writerows(rows)
    print("Matched EIDs. Times in us, effective bandwidth in decimal GB/s.")
    print("path          cores     N      mean    median       p95      GB/s")
    for mode in MODES:
        for c in (1, 2):
            ts = sorted(t for p, n, _, _, t, _ in rows if (p, n) == (mode, c))
            mean = statistics.mean(ts)
            p95 = ts[math.ceil(0.95 * len(ts)) - 1]
            print(f"{mode:13} {c:5} {len(ts):5} {mean:9.2f} {statistics.median(ts):9.2f}"
                  f" {p95:9.2f} {PAYLOAD / (1000 * mean):9.3f}")


if __name__ == "__main__":
    main(Path(sys.argv[1]), int(sys.argv[2]))
