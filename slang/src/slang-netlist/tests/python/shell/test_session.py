"""The in-process pipeline: build, retain, and report status."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class SessionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_status(self):
        result = queries.status(self.session)
        self.assertEqual(result["protocol"], 1)
        self.assertTrue(result["ast_available"])
        self.assertGreater(result["counts"]["nodes"], 0)
        self.assertIn("netlist", result["timings"])
        self.assertIn("tool_version", result)
        self.assertGreaterEqual(result["elapsed_seconds"], 0)

    def test_session_keeps_objects_alive(self):
        self.assertIsNotNone(self.session.driver)
        self.assertIsNotNone(self.session.compilation)
        self.assertIsNotNone(self.session.analysis_manager)
        self.assertGreater(self.session.graph.num_nodes(), 0)
        self.assertGreaterEqual(len(self.session.syntax_trees), 1)


if __name__ == "__main__":
    unittest.main()
