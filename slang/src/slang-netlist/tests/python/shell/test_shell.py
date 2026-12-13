"""Drive the local REPL through stdin."""

import subprocess
import sys
import unittest
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ShellTest(unittest.TestCase):
    def test_interactive_status(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             str(FIXTURES / "basic.sv"), "--interactive", "--plain"],
            input="status()\n",
            capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("slang-mhdlc-py", result.stderr)


if __name__ == "__main__":
    unittest.main()
