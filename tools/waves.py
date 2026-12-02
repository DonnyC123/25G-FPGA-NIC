import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

DUMPS = ("dump.fst", "dump.vcd")


def outputs_dir(label: str) -> Path:
    pkg, _, name = label.lstrip("@").lstrip("/").partition(":")
    return Path("bazel-testlogs") / pkg / (name or Path(pkg).name) / "test.outputs"


def find_dump(out: Path) -> Path | None:
    for name in DUMPS:
        if (out / name).is_file():
            return out / name
    zipped = out / "outputs.zip"
    if zipped.is_file():
        with zipfile.ZipFile(zipped) as z:
            for name in DUMPS:
                if name in z.namelist():
                    return Path(z.extract(name, tempfile.mkdtemp(prefix="waves_")))
    return None


def main() -> None:
    ap = argparse.ArgumentParser(description="Open a cocotb test's waveform in Surfer")
    ap.add_argument("target", help="test label, e.g. //hw/rx_top/tb:rx_top_test")
    ap.add_argument("--run", action="store_true", help="run bazel test --config=waves on the target first")
    ap.add_argument("--filter", help="only run cocotb tests matching this regex (with --run)")
    args = ap.parse_args()

    os.chdir(os.environ.get("BUILD_WORKSPACE_DIRECTORY", "."))
    if args.run:
        cmd = ["bazel", "test", "--config=waves", "--test_output=errors", args.target]
        if args.filter:
            cmd.append(f"--test_env=COCOTB_TEST_FILTER={args.filter}")
        print("$ " + " ".join(cmd), flush=True)
        subprocess.run(cmd, check=False)

    out = outputs_dir(args.target)
    dump = find_dump(out)
    if dump is None:
        sys.exit(f"no {' or '.join(DUMPS)} in {out}\nrun: bazel test --config=waves {args.target}")
    viewer = shutil.which("surfer")
    if viewer is None:
        sys.exit("surfer not found: brew install surfer")
    print(f"opening {dump}")
    subprocess.Popen(
        [viewer, str(dump.resolve())],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )


if __name__ == "__main__":
    main()
