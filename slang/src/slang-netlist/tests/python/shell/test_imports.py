"""Verify that the pyslang extensions and the fixtures are reachable."""

import unittest
from pathlib import Path

import pyslang
import pyslang_netlist

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ImportTest(unittest.TestCase):
    def test_extensions_import(self):
        self.assertTrue(hasattr(pyslang, "driver"))
        self.assertTrue(hasattr(pyslang, "syntax"))
        self.assertTrue(hasattr(pyslang_netlist, "NetlistGraph"))

    def test_fixtures_exist(self):
        self.assertTrue((FIXTURES / "basic.sv").is_file())
        self.assertTrue((FIXTURES / "macros.sv").is_file())


if __name__ == "__main__":
    unittest.main()
