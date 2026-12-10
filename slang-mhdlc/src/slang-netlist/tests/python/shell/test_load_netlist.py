"""--load-netlist sessions serve graph queries but reject AST queries."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.protocol import RpcError
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class LoadNetlistTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.netlist_path = os.path.join(cls.tmp.name, "design.json")
        binary = os.environ["SLANG_NETLIST_BIN"]
        subprocess.run([binary, str(FIXTURES / "basic.sv"),
                        "--save-netlist", cls.netlist_path],
                       check=True, capture_output=True, text=True)
        cls.session = DesignSession.build([], load_netlist=cls.netlist_path)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_graph_queries_work(self):
        self.assertFalse(self.session.ast_available)
        result = queries.status(self.session)
        self.assertGreater(result["counts"]["nodes"], 0)
        drivers = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(drivers["bits"]), 1)

    def test_ast_queries_unavailable(self):
        for method, params in (("params", {"instance": "top.u_mid"}),
                               ("connections", {"instance": "top.u_mid"}),
                               ("macros", {})):
            with self.assertRaises(RpcError) as caught:
                getattr(queries, method)(self.session, **params)
            self.assertEqual(caught.exception.code, "unavailable")

    def test_where_returns_location_only(self):
        drivers = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        node_id = drivers["bits"][0]["driver"]["id"]
        result = queries.where(self.session, {"id": node_id})
        self.assertIn("source", result)
        self.assertIsNotNone(result["source"])
        self.assertIsNone(result["macro"])


if __name__ == "__main__":
    unittest.main()
