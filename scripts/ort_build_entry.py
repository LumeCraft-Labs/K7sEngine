from pathlib import Path
import runpy
import sys


source_root = Path(sys.argv[1]).resolve()
build_script = source_root / "tools" / "ci_build" / "build.py"
sys.path[:0] = [
    str(source_root / "tools" / "ci_build"),
    str(source_root / "tools" / "python"),
]
sys.argv = [str(build_script), *sys.argv[2:]]
runpy.run_path(str(build_script), run_name="__main__")
