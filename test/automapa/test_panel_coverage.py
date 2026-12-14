from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class PanelCoverageTest(unittest.TestCase):
    def test_selected_tiles(self):
        with tempfile.TemporaryDirectory() as work:
            exe = str(Path(work) / "coverage")
            subprocess.run(["g++", "-std=c++20", "-I", str(ROOT / "include"), "-I", str(ROOT / "src"),
                            str(ROOT / "test/automapa/panel_coverage_harness.cpp"), "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
