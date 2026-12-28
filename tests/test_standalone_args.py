"""Check the standalone driver's exit codes and deterministic replay arguments."""

from pathlib import Path
import subprocess
import sys


def check(binary, args, expected, marker):
    proc = subprocess.run(
        [binary, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, timeout=5, check=False,
    )
    if proc.returncode != expected or marker not in proc.stdout:
        raise RuntimeError(f"{args} returned {proc.returncode}: {proc.stdout}")
    if expected and "FUZZ-CLEAN" in proc.stdout:
        raise RuntimeError(f"Invalid run reported success: {args}")


def main():
    binary = str(Path(sys.argv[1]).resolve())
    for args in [
        ("1", "417oops", "2"),
        ("1", "-1", "2"),
        ("1", "18446744073709551616", "2"),
        ("nan", "417", "2"),
        ("inf", "417", "2"),
        ("0", "417", "2"),
        ("1", "417", "-1"),
        ("1", "417", "0"),
        ("1", "417", "18446744073709551616"),
        ("1", "417", "2oops"),
    ]:
        check(binary, args, 2, "usage:")
    for seed in ["0", "417", "4294967295"]:
        check(binary, ("0.5", seed, "2"), 0, "FUZZ-CLEAN inputs=2 ")
    print("Standalone argument checks passed")


if __name__ == "__main__":
    main()
