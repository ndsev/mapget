"""Install the wheel's requirements using a private build of the sibling math sources."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def install(requirement: str, sibling: Path) -> None:
    # Separate venvs do not isolate setuptools' build/ and egg-info in a local
    # project. Snapshot the working sources, including uncommitted changes, not
    # the output of another wheel build. Only the snapshot gets written by pip.
    with tempfile.TemporaryDirectory(prefix="mapget-test-wheel-") as work:
        source = shutil.copytree(
            sibling,
            Path(work) / "ndslive-math",
            ignore=shutil.ignore_patterns(
                ".git", ".venv", "build", "dist", "*.egg-info", "__pycache__", ".*_cache"
            ),
        )
        subprocess.run(
            [sys.executable, "-m", "pip", "install", requirement, str(source)], check=True
        )


if __name__ == "__main__":
    install(sys.argv[1], Path(sys.argv[2]))
