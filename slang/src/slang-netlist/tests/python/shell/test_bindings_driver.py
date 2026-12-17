"""Bindings needed by the session pipeline: list-form CLI parsing and flags."""

import unittest
from pathlib import Path

import pyslang

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class DriverBindingTest(unittest.TestCase):
    def test_parse_command_line_accepts_list(self):
        driver = pyslang.driver.Driver()
        driver.addStandardArgs()
        self.assertTrue(driver.parseCommandLine([str(FIXTURES / "basic.sv")]))
        self.assertTrue(driver.processOptions())
        self.assertTrue(driver.parseAllSources())
        self.assertGreaterEqual(len(driver.syntaxTrees), 1)

    def test_num_threads_property(self):
        driver = pyslang.driver.Driver()
        driver.addStandardArgs()
        driver.parseCommandLine(["-j", "2", str(FIXTURES / "basic.sv")])
        self.assertEqual(driver.numThreads, 2)

    def test_annotate_macros_flag_exists(self):
        self.assertTrue(hasattr(pyslang.PreprocessOutputFlags, "AnnotateMacros"))


if __name__ == "__main__":
    unittest.main()
