"""AST-level queries: ports, parameters, connections, hierarchy."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class AstQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_params(self):
        result = queries.params(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["params"]}
        self.assertIn("W", by_name)
        self.assertEqual(str(by_name["W"]["value"]), "8")
        self.assertTrue(by_name["W"]["is_overridden"])

    def test_ports(self):
        result = queries.ports(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["ports"]}
        self.assertEqual(set(by_name), {"i0", "i1", "o0"})
        self.assertTrue(by_name["i0"]["connected"])
        self.assertEqual(by_name["o0"]["width"], 8)
        self.assertIn("logic", by_name["i0"]["type"])

    def test_connections(self):
        result = queries.connections(self.session, instance="top.u_mid")
        by_name = {item["port"]: item for item in result["connections"]}
        self.assertEqual(by_name["i0"]["actual"], "x")
        self.assertEqual(by_name["i1"]["actual"], "z")
        self.assertEqual(by_name["o0"]["actual"], "y")

    def test_hierarchy(self):
        result = queries.hierarchy(self.session)
        found = {item["path"] for item in result["instances"]}
        self.assertIn("top", found)
        self.assertIn("top.u_mid", found)
        self.assertIn("top.u_mid.u_leaf", found)
        leaf = next(item for item in result["instances"]
                    if item["path"] == "top.u_mid.u_leaf")
        self.assertEqual(leaf["definition"], "leaf")


if __name__ == "__main__":
    unittest.main()
