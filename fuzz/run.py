#!/usr/bin/env python3
"""Run the fuzz targets with bounded time and memory. See docs/testing.md."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

here = Path(__file__).resolve().parent
stages = ["lexing", "parsing", "generating", "documents", "checking", "lowering"]


def seeds(stage):
    if stage == "documents":
        return [here / "seeds/xml", here / "regressions/xml"]
    return [here / "seeds/valid", here / "seeds/invalid", here / "seeds/syntax", here / "regressions"]


def isolated(program):
    """Whether the program lacks every function that starts tools or imports files."""
    symbols = subprocess.run(["nm", "-C", program], capture_output=True, text=True, check=True).stdout
    return not re.search(r"ExecuteAndWait|ExecuteNoWait|clang_parse|alloy::Loader| U (exec|fork|posix_spawn)", symbols)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="build directory configured with -DALLOY_FUZZ=ON")
    parser.add_argument("--seconds", type=int, default=10, help="time for each process (default 10)")
    parser.add_argument("--jobs", type=int, default=1, help="processes for each stage (default 1)")
    parser.add_argument("--stage", choices=stages, action="append", help="run only this stage, may be repeated")
    parser.add_argument("--corpus", type=Path, help="keep new inputs here and continue from them")
    parser.add_argument("--seed", type=int, default=1, help="seed of the first process (default 1)")
    args = parser.parse_args()
    if args.seconds < 1 or args.jobs < 1 or args.seed < 1:
        parser.error("expected positive numbers")
    for stage in args.stage or stages:
        if not isolated(args.build / f"fuzz-{stage}"):
            sys.exit(f"fuzz-{stage} can start programs or import files, refusing to run it")
    findings = args.build.resolve() / "findings"
    findings.mkdir(exist_ok=True)
    started = time.time()
    failed = False
    with tempfile.TemporaryDirectory(prefix="alloy fuzz ") as tmp:
        corpus = args.corpus.resolve() if args.corpus else Path(tmp) / "corpus"
        running = []
        for stage in args.stage or stages:
            # The first directory receives new inputs, the others are only read.
            own = corpus / stage
            own.mkdir(parents=True, exist_ok=True)
            words = here / ("svd.dict" if stage == "documents" else "alloy.dict")
            for job in range(args.jobs):
                log = open(Path(tmp) / f"{stage}-{job}.log", "w+b")
                command = [args.build.resolve() / f"fuzz-{stage}", f"-max_total_time={args.seconds}",
                           "-timeout=20", "-rss_limit_mb=2048", "-max_len=16000", "-print_final_stats=1",
                           f"-seed={args.seed + job}", f"-dict={words}", f"-artifact_prefix={findings}/{stage}-",
                           own, *[d for d in seeds(stage) if d.is_dir()]]
                # An empty directory and environment leave nothing to depend on.
                keep = {k: os.environ[k] for k in ("PATH", "ASAN_OPTIONS", "UBSAN_OPTIONS") if k in os.environ}
                running.append((stage, log, subprocess.Popen(command, cwd=tmp, env=keep, stdout=log, stderr=log)))
        for stage, log, process in running:
            try:
                status = process.wait(args.seconds + 120)
            except subprocess.TimeoutExpired:
                process.kill()
                status = process.wait()
            log.seek(0)
            text = log.read().decode(errors="replace")
            log.close()
            runs = re.search(r"number_of_executed_units: (\d+)", text)
            print(f"{stage}: {runs[1] if runs else 'unknown'} inputs, {'ok' if status == 0 else 'FAILED'}")
            if status:
                failed = True
                print(text[-6000:])
                if artifact := re.search(r"Test unit written to (.*)", text):
                    print(f"reproduce with:\n  {args.build}/fuzz-{stage} '{artifact[1]}'\n"
                          f"minimize with:\n  {args.build}/fuzz-{stage} -minimize_crash=1 -runs=20000 "
                          f"-exact_artifact_path=minimized '{artifact[1]}'")
    print(f"finished in {time.time() - started:.0f} s")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
