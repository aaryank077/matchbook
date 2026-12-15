"""Differential fuzzer: the C engine must produce exactly the same output as
the Python reference model on random order flow.

Some runs also simulate a crash: run the engine with a journal on the first
part of the flow, chop the journal file at a random byte (a torn write), then
restart on the rest. After recovery the engine must behave exactly as if only
the fully written records had ever been received.

WAL runs do the same with the segmented journal (-d): tiny segments, frequent
snapshots that delete old segments, a one- to eight-block clock cache, and
"J <seq>" retransmission requests sprinkled through the flow. The torn write
hits the newest segment, the only one still being written. A model of the
WAL's segment rolls predicts which records are still retained.

    python3 tools/fuzz.py --binary build/matchbook-san --runs 300
"""
from __future__ import annotations

import argparse
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import reference  # noqa: E402

RECORD_SIZE = 32  # must match JR_RECORD_SIZE in include/journal.h


def random_flow(rng: random.Random, n: int, max_price: int) -> list[str]:
    """Small price range and id space so orders collide, cross, and get reused a lot."""
    cmds = []
    next_id = 1
    for _ in range(n):
        r = rng.random()
        side = rng.choice("BS")
        if r < 0.55:
            # Mostly valid, occasionally an edge or invalid value.
            price = rng.choice([rng.randint(1, max_price)] * 18 + [0, max_price + 1])
            qty = rng.choice([rng.randint(1, 20)] * 19 + [0])
            oid = next_id if rng.random() < 0.9 else rng.randint(0, next_id)
            next_id += 1
            cmds.append(f"L {oid} {side} {price} {qty}")
        elif r < 0.70:
            cmds.append(f"C {rng.randint(0, next_id)}")
        elif r < 0.82:
            # Qty up to 25 against resting sizes of 1-20, so some reduces exceed what remains.
            cmds.append(f"X {rng.randint(0, next_id)} {rng.randint(0, 25)}")
        elif r < 0.93:
            # Occasionally reuse an id, which may belong to a resting order.
            oid = next_id if rng.random() < 0.9 else rng.randint(0, next_id)
            next_id += 1
            cmds.append(f"M {oid} {side} {rng.randint(0, 30)}")
        else:
            cmds.append("P")
    return cmds


def run_engine(binary: str, cmds: list[str], max_price: int, max_orders: int, journal: str | None = None,
               extra: list[str] | None = None) -> list[str]:
    args = [binary, "-p", str(max_price), "-n", str(max_orders)]
    if journal:
        args += ["-j", journal, "--fsync-every", "1"]
    args += extra or []
    proc = subprocess.run(args, input="\n".join(cmds) + "\n", capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"engine exited {proc.returncode}: {proc.stderr}")
    return proc.stdout.splitlines()


def flatten(per_command: list[list[str]]) -> list[str]:
    return [line for out in per_command for line in out]


def first_diff(a: list[str], b: list[str]) -> str:
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f"line {i}: engine={x!r} reference={y!r}"
    return f"length differs: engine={len(a)} reference={len(b)}"


def plain_run(binary: str, seed: int) -> str | None:
    rng = random.Random(seed)
    max_price = rng.choice([5, 20, 100])
    max_orders = rng.choice([3, 10, 50, 1000])
    cmds = random_flow(rng, rng.randint(50, 1500), max_price)
    got = run_engine(binary, cmds, max_price, max_orders)
    want = flatten(reference.run(cmds, max_price, max_orders))
    if got != want:
        Path(f"fuzz-failure-{seed}.txt").write_text("\n".join(cmds) + "\n")
        return f"seed {seed} (-p {max_price} -n {max_orders}): {first_diff(got, want)}"
    return None


def crash_run(binary: str, seed: int) -> str | None:
    rng = random.Random(seed)
    max_price = rng.choice([5, 20, 100])
    max_orders = rng.choice([10, 1000])
    cmds = [c for c in random_flow(rng, rng.randint(100, 800), max_price) if c != "P"]
    split = rng.randint(1, len(cmds) - 1)
    first, second = cmds[:split], cmds[split:]

    with tempfile.TemporaryDirectory() as tmp:
        journal = os.path.join(tmp, "journal.bin")
        run_engine(binary, first, max_price, max_orders, journal)
        size = os.path.getsize(journal)
        if size != split * RECORD_SIZE:
            return f"seed {seed}: journal has {size} bytes, expected {split * RECORD_SIZE}"

        cut = rng.randint(0, size)  # torn write anywhere, including mid-record
        with open(journal, "r+b") as f:
            f.truncate(cut)
        survived = cut // RECORD_SIZE

        got = run_engine(binary, second, max_price, max_orders, journal)

    per_command = reference.run(first[:survived] + second, max_price, max_orders)
    want = flatten(per_command[survived:])
    if got != want:
        return f"seed {seed} crash run (split {split}, cut {cut}): {first_diff(got, want)}"
    return None


class WalModel:
    """Which journal records the WAL still holds: mirrors the segment roll and snapshot rule in src/wal.c."""

    def __init__(self, segment_records: int, snapshot_every: int):
        self.r, self.k = segment_records, snapshot_every
        self.records: list[str] = []  # journaled commands, by sequence number
        self.active_start = 0         # first seq of the newest segment
        self.base = 0                 # oldest retained seq

    def append(self, cmd: str) -> None:
        n = len(self.records)
        if n - self.active_start >= self.r:  # newest segment is full: seal it, maybe compact
            self.active_start = n
            if self.k and (n // self.r) % self.k == 0:
                self.base = n
        self.records.append(cmd)

    def query(self, seq: int) -> str:
        return f"J {seq} {self.records[seq]}" if self.base <= seq < len(self.records) else f"J {seq} NONE"


def expected_wal_output(prefix: list[str], cmds: list[str], model: WalModel, max_price: int, max_orders: int) -> list[str]:
    """Reference output for `cmds` after the journaled commands `prefix` were recovered."""
    plain = [c for c in cmds if not c.startswith("J")]
    per_command = iter(reference.run(prefix + plain, max_price, max_orders)[len(prefix):])
    out = []
    for c in cmds:
        if c.startswith("J"):
            out.append(model.query(int(c.split()[1])))
        else:
            out.extend(next(per_command))
            if c != "P":
                model.append(c)
    return out


def wal_run(binary: str, seed: int) -> str | None:
    rng = random.Random(seed)
    max_price = rng.choice([5, 20, 100])
    max_orders = rng.choice([10, 1000])
    seg = rng.choice([1, 2, 3, 5, 8, 130, 300])  # 130 and 300 span more than one 128-record cache block
    every = rng.choice([0, 1, 2, 3])
    extra = ["--segment-records", str(seg), "--snapshot-every", str(every),
             "--cache-blocks", str(rng.choice([1, 2, 3, 8])), "--fsync-every", "1"]
    cmds, journaled = [], 0
    for c in random_flow(rng, rng.randint(100, 800), max_price):
        cmds.append(c)
        journaled += c != "P"
        if rng.random() < 0.15:
            # A retransmission request: usually for a recent record (the active
            # segment, whose cached block appends write through), sometimes for
            # any record (often compacted away), sometimes for one not written yet.
            r = rng.random()
            if r < 0.6:
                seq = max(0, journaled - rng.randint(1, 12))
            elif r < 0.9:
                seq = rng.randint(0, journaled)
            else:
                seq = journaled + rng.randint(0, 1)
            cmds.append(f"J {seq}")
    split = rng.randint(1, len(cmds) - 1)
    first, second = cmds[:split], cmds[split:]
    model = WalModel(seg, every)
    tag = f"seed {seed} wal run (segment {seg}, snapshot every {every}, split {split})"

    with tempfile.TemporaryDirectory() as tmp:
        wal = os.path.join(tmp, "wal")
        args = extra + ["-d", wal]
        got = run_engine(binary, first, max_price, max_orders, extra=args)
        want = expected_wal_output([], first, model, max_price, max_orders)
        if got != want:
            return f"{tag}, first part: {first_diff(got, want)}"

        segments = sorted(f for f in os.listdir(wal) if f.startswith("seg-"))
        newest = os.path.join(wal, segments[-1])
        size = os.path.getsize(newest)
        if size != (len(model.records) - model.active_start) * RECORD_SIZE:
            return f"{tag}: newest segment has {size} bytes, model expects " \
                   f"{(len(model.records) - model.active_start) * RECORD_SIZE}"
        cut = rng.randint(0, size)  # torn write anywhere in the newest segment
        with open(newest, "r+b") as f:
            f.truncate(cut)
        del model.records[model.active_start + cut // RECORD_SIZE:]

        got = run_engine(binary, second, max_price, max_orders, extra=args)
    want = expected_wal_output(list(model.records), second, model, max_price, max_orders)
    if got != want:
        return f"{tag}, after crash (cut {cut}): {first_diff(got, want)}"
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", default="build/matchbook")
    parser.add_argument("--runs", type=int, default=200)
    parser.add_argument("--seed", type=int, default=1, help="first seed")
    args = parser.parse_args()

    failures = []
    for i in range(args.runs):
        seed = args.seed + i
        check = crash_run if i % 4 == 3 else wal_run if i % 4 == 1 else plain_run
        try:
            err = check(args.binary, seed)
        except Exception as e:  # the engine exited nonzero, e.g. on a WAL read error
            err = f"seed {seed} ({check.__name__}): {e}"
        if err:
            failures.append(err)
            print("MISMATCH", err, file=sys.stderr)
    crash_runs = args.runs // 4
    wal_runs = (args.runs + 2) // 4
    print(f"{args.runs} runs ({args.runs - crash_runs - wal_runs} differential, {crash_runs} journal crash-recovery, "
          f"{wal_runs} WAL crash-recovery), {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
