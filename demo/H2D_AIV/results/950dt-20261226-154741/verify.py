"""Validate the archived dual-core READ reports and recalculate the two timed series."""
import csv
import math
from pathlib import Path
import re
from statistics import mean, median

ROOT = Path(__file__).resolve().parent
PAYLOAD = 8192 * 656
WARMUP = 10
SAMPLES = 100


def check(condition, context):
    if not condition:
        raise ValueError(context)


def read_log(name, blocks, batch, rounds):
    text = (ROOT / (name + ".log")).read_text(encoding="utf-8")
    mode = "smoke" if rounds == 0 else "read"
    check(f"[host] source intact\n[PASS] {mode}\nrc=0\n" in text, name)
    check("[FAIL]" not in text, name)
    pages = re.findall(r"\[numa\] (\S+) node=3 pages=(\d+)/(\d+)", text)
    check([p[0] for p in pages] == ["first-touch", "registered", "final"], name)
    check(all(x == y and int(x) > 0 for _, x, y in pages), name)
    channels = re.findall(r"\[core[01]\] jetty=(\d+) host_jetty=(\d+) tpn=(\d+) sq=32768 cq=32768", text)
    check(len(channels) == 2 and all(a != b for a, b in zip(*channels)), name)
    lines = text.splitlines()
    starts = [i for i, s in enumerate(lines) if re.match(r"\[(probe|read)\] round=", s)]
    check(len(starts) == rounds + 1, name)
    sq = [0, 0]
    cq = [0, 0]
    times = []
    for turn, start in enumerate(starts):
        phase, n, size, group = ("read", blocks, 656, batch) if turn else ("probe", 2, 4096, 1)
        context = f"{name} {phase} {turn}"
        check(lines[start] == f"[{phase}] round={turn or 1} cores=2 blocks={n} bytes={size} batch={group}", context)
        for core, count in enumerate(((n + 1) // 2, n // 2)):
            first = (n + 1) // 2 if core else 0
            completions = (count + group - 1) // group
            sq[core] += count
            cq[core] += completions
            line = lines[start + 1 + core]
            prefix = (f"[core{core}] first={first} blocks={count} submitted={count} "
                      f"doorbells={completions} cqes={completions} pi={sq[core]} ci={cq[core]} result=0 ")
            check(line.startswith(prefix), context)
            status = re.fullmatch(r"cqe=([0-9a-f]{8}) max_poll=(\d+)", line[len(prefix):])
            check(status and 0 < int(status[2]) <= 1000000, context)
            word = int(status[1], 16)
            owner = 1 ^ (((cq[core] - 1) // 32768) & 1)
            check(word >> 16 == 0 and ((word >> 2) & 1) == owner, context)
        verified = f"[{phase}] verified payload={n * size} B, padding and guard intact, kernel_us="
        check(lines[start + 3].startswith(verified), context)
        us = float(lines[start + 3][len(verified):])
        check(math.isfinite(us) and us > 0, context)
        if turn:
            times.append(us)
    print(f"{name}: probe + {len(times)} rounds OK")
    return times


def summary(label, values):
    avg = mean(values)
    p95 = sorted(values)[math.ceil(0.95 * len(values)) - 1]
    return [label, len(values), f"{avg:.5f}", f"{median(values):.4f}", f"{p95:.3f}",
            f"{PAYLOAD / (1000 * avg):.6f}", f"{min(values):.3f}", f"{max(values):.3f}"]


def main():
    read_log("smoke", 0, 0, 0)
    read_log("full", 8192, 128, 1)
    read_log("tail", 513, 128, 1)
    read_log("batch31", 8192, 31, 1)
    read_log("wrap", 8192, 1, 8)
    groups = {name: read_log(name, 8192, 128, WARMUP + SAMPLES) for name in ("perf1", "perf2")}
    with (ROOT / "samples.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["group", "round", "phase", "kernel_us", "payload_GB_s"])
        for name, values in groups.items():
            for turn, us in enumerate(values, 1):
                phase = "warmup" if turn <= WARMUP else "sample"
                writer.writerow([name, turn, phase, f"{us:.3f}", f"{PAYLOAD / (1000 * us):.6f}"])
    measured = {name: data[WARMUP:] for name, data in groups.items()}
    measured["all"] = measured["perf1"] + measured["perf2"]
    with (ROOT / "summary.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["group", "n", "mean_us", "p50_us", "p95_us", "payload_GB_s", "min_us", "max_us"])
        for name, data in measured.items():
            writer.writerow(summary(name, data))


if __name__ == "__main__":
    main()
