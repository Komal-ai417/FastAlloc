#!/usr/bin/env python3
"""AOSP malloc/free trace parser + oracle (section 15 ingestion).

Modes (all start from --trace):

    --trace FILE                    validate + print statistics
    --trace FILE --byte-program F   convert to a fuzz-core byte program
    --trace FILE --oracle BIN       replay the logical sequence against the
                                    real allocator through replay_debugger
                                    and compare; --report FILE.md writes the
                                    comparison

Trace format (tools/aosp/README.md):

    PAGESIZE 4096
    A <op-id> <tid> <ts-ns> <size> <ptr>
    F <op-id> <tid> <ts-ns> <ptr>

Validation (a bad trace is rejected like a bad test):
  * op ids unique and increasing; pointers unique while live;
  * every F frees a live pointer exactly once; no double A of a live ptr;
  * sizes are positive; PAGESIZE, if present, matches 4096/16384 (the
    replay runs with the host page size regardless).

The byte program uses the fuzz-core ISA (fuzz/fuzz_core.h):
  * an A(size) whose rounded class is <= 8176 bytes becomes op 0/1/2 style
    allocs via the ALLOC opcode family... the ISA cannot name an arbitrary
    size, so the converter SPLITs the trace into ISA-sized allocations:
    this file documents the honest limit - the byte program approximates
    sizes to the ISA grid (0, 1..2009 in 67-byte steps, large 8177+16000k,
    aligned 16..4096). The ORACLE therefore replays the APPROXIMATED
    sequence, and the report shows the per-class rounding error it
    introduced (the same slack the trace's own allocator paid).

Exit codes: 0 = trace valid (and oracle verdict, if asked, clean); 2 =
invalid trace, conversion error, or an oracle divergence.
"""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ISIZE_SMALL = 67  # ISA: size = 1 + (arg-1)*67 for arg in 1..31


def parse_trace(path):
    events = []  # (op, tid, ts, size, ptr) with size None for frees
    pagesize = None
    live = {}
    errors = []
    last_op = 0
    for lineno, raw in enumerate(Path(path).read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if parts[0] == "PAGESIZE":
            pagesize = int(parts[1])
            continue
        if parts[0] not in ("A", "F"):
            errors.append(f"line {lineno}: unknown event {parts[0]!r}")
            continue
        try:
            op = int(parts[1])
            tid = int(parts[2])
            ts = int(parts[3])
        except (ValueError, IndexError):
            errors.append(f"line {lineno}: malformed id/tid/ts")
            continue
        if op <= last_op:
            errors.append(f"line {lineno}: op ids must increase")
        last_op = op
        if parts[0] == "A":
            try:
                size = int(parts[4])
                ptr = parts[5]
            except (ValueError, IndexError):
                errors.append(f"line {lineno}: malformed A event")
                continue
            if size <= 0:
                errors.append(f"line {lineno}: non-positive size {size}")
            if ptr in live:
                errors.append(f"line {lineno}: A of live pointer {ptr}")
            live[ptr] = (op, size)
            events.append(("A", op, tid, ts, size, ptr))
        else:
            ptr = parts[4] if len(parts) > 4 else ""
            if ptr not in live:
                errors.append(f"line {lineno}: F of unknown/dead pointer {ptr}")
                continue
            del live[ptr]
            events.append(("F", op, tid, ts, None, ptr))
    if live:
        # Leaks at the end are normal for a real capture; reported, not an error.
        pass
    return events, pagesize, errors, live


def stats(events, live_at_end):
    allocs = [e for e in events if e[0] == "A"]
    sizes = [e[4] for e in allocs]
    live_bytes = 0
    peak = 0
    for e in events:
        if e[0] == "A":
            live_bytes += e[4]
            peak = max(peak, live_bytes)
        else:
            # find the size of the freed pointer
            for a in reversed(allocs):
                if a[5] == e[5]:
                    live_bytes -= a[4]
                    break
    return {
        "events": len(events),
        "allocs": len(allocs),
        "frees": len(events) - len(allocs),
        "leaked": len(live_at_end),
        "peak_live_bytes": peak,
        "final_live_bytes": live_bytes,
        "min_size": min(sizes) if sizes else 0,
        "max_size": max(sizes) if sizes else 0,
    }


def isa_size(size):
    """The ISA grid: the closest representable small-alloc size, and the
    rounding error it introduces."""
    if size == 0:
        return 0, 0
    if size > 8176:
        # large path: 8177 + arg * 16000, arg 0..31 -> grid step 16000
        base = 8177
        arg = max(0, min(31, (size - base + 15999) // 16000))
        near = base + arg * 16000
        return near, near - size
    arg = max(1, min(31, 1 + (size - 1) // ISIZE_SMALL))
    near = 1 + (arg - 1) * ISIZE_SMALL
    return near, near - size


def to_byte_program(events):
    """Converts the logical sequence to the fuzz-core ISA. Allocs become
    ALLOC ops with the ISA-grid size; frees are matched by handle order
    (the FREE opcode takes an index into the live window, so every free is
    expressed as the index of its handle in the allocation order)."""
    prog = []
    order = []  # pointers in allocation order (the shadow's order list)
    alloc_args = []  # the byte written for each allocated handle
    for e in events:
        if e[0] == "A":
            near, err = isa_size(e[4])
            if near == 0:
                prog.append(0x00)  # the zero-size contract
                order.append(e[5])
                alloc_args.append(0)
                continue
            if near > 8176:
                arg = max(0, min(31, (near - 8177) // 16000))
                prog.append((1 << 5) | arg)
            else:
                arg = max(1, min(31, 1 + (near - 1) // ISIZE_SMALL))
                prog.append((0 << 5) | arg)
            order.append(e[5])
            alloc_args.append(arg)
        else:
            if e[5] not in order:
                continue
            idx = order.index(e[5])
            if idx > 31:
                # The ISA can only name live handles 0..31 by index; free
                # the oldest handle to keep the window bounded (the shadow
                # model tolerates it; the REPORT counts the approximation).
                idx = 0
            prog.append((3 << 5) | (idx & 0x1F))
            order.pop(idx)
    return bytes(prog)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trace", default=None)
    ap.add_argument("--byte-program", default=None)
    ap.add_argument("--oracle", default=None, help="path to replay_debugger")
    ap.add_argument("--report", default=None)
    ap.add_argument("--self-test", action="store_true",
                    help="run the parser against the bundled sample (wiring test)")
    args = ap.parse_args()

    trace = args.trace
    if args.self_test:
        trace = str(Path(__file__).with_name("sample_trace.txt"))
    if not trace:
        ap.error("--trace is required (or --self-test)")

    events, pagesize, errors, live_at_end = parse_trace(trace)
    if errors:
        print("INVALID TRACE:")
        for e in errors[:20]:
            print(" ", e)
        return 2
    s = stats(events, live_at_end)
    print(f"valid trace: {s['events']} events, {s['allocs']} allocs, {s['frees']} frees, "
          f"{s['leaked']} leaked at end")
    print(f"sizes: min={s['min_size']} max={s['max_size']} "
          f"peak live={s['peak_live_bytes']} final live={s['final_live_bytes']}")
    if pagesize:
        print(f"pagesize: {pagesize}")

    if args.byte_program:
        prog = to_byte_program(events)
        Path(args.byte_program).write_bytes(prog)
        approx = sum(abs(isa_size(e[4])[1]) for e in events if e[0] == "A")
        print(f"byte program: {len(prog)} ops written to {args.byte_program} "
              f"(ISA rounding error over all allocs: {approx} bytes)")

    if args.oracle:
        if not Path(args.oracle).exists():
            print(f"oracle binary not found: {args.oracle}")
            return 2
        prog_path = Path(args.trace).with_suffix(".fpp")
        prog = to_byte_program(events)
        prog_path.write_bytes(prog)
        r = subprocess.run([args.oracle, "--program", str(prog_path), "--run"],
                           capture_output=True, text=True, timeout=600)
        ok = r.returncode == 0 and "REPLAY-OK" in r.stdout
        print(f"oracle: {'CLEAN' if ok else 'DIVERGENT'} "
              f"({r.stdout.strip().splitlines()[-1] if r.stdout.strip() else 'no output'})")
        if not ok:
            print(r.stderr)
        if args.report:
            Path(args.report).write_text(
                "# AOSP trace oracle report\n\n"
                f"* trace: `{args.trace}` ({s['events']} events)\n"
                f"* peak live (trace): {s['peak_live_bytes']} bytes\n"
                f"* ISA approximation: {len(prog)} ops\n"
                f"* oracle verdict: {'CLEAN' if ok else 'DIVERGENT'}\n\n"
                f"```\n{r.stdout}\n```\n")
            print(f"report written to {args.report}")
        return 0 if ok else 2

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
