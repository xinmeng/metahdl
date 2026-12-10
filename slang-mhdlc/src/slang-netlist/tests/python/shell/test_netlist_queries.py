"""Graph-level queries over a small design."""

import json
import os
import subprocess
import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def paths(refs):
    return {ref.get("path") for ref in refs}


class NetlistQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_find(self):
        result = queries.find(self.session, pattern="top.u_mid.*")
        self.assertGreaterEqual(len(result["nodes"]), 3)
        self.assertIn("top.u_mid.o0", paths(result["nodes"]))

    def test_drivers_per_bit(self):
        result = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(result["bits"]), 1)
        kinds = {item["driver"]["kind"] for item in result["bits"]}
        self.assertIn("Port", kinds)
        self.assertTrue(any((item["driver"]["path"] or "").endswith("u_leaf.y")
                            for item in result["bits"]))
        for item in result["bits"]:
            hi, lo = item["bounds"]
            self.assertGreaterEqual(hi, lo)

    def test_drivers_dedup(self):
        result = queries.drivers(self.session, {"path": "top.u_mid.o0"},
                                 dedup=True)
        self.assertGreaterEqual(len(result["drivers"]), 1)
        ids = [ref["id"] for ref in result["drivers"]]
        self.assertEqual(len(ids), len(set(ids)))

    def test_loads_direct(self):
        result = queries.loads(self.session, {"path": "top.u_mid.i1"})
        loaded_paths = {item["node"]["path"] for item in result["loads"]}
        self.assertTrue(
            any(path and "u_leaf" in path for path in loaded_paths))

    def test_fan_in_fan_out(self):
        fan_out = queries.fan_out(self.session, {"path": "top.u_mid.i0"})
        self.assertGreaterEqual(len(fan_out["nodes"]), 1)
        fan_in = queries.fan_in(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(fan_in["nodes"]), 1)

    def test_path(self):
        result = queries.path(self.session,
                              **{"from": {"path": "top.u_mid.i0"},
                                 "to": {"path": "top.u_mid.o0"}})
        self.assertGreaterEqual(len(result["path"]), 2)
        self.assertIsNone(result["path"][0]["edge"])
        self.assertTrue(all(step["edge"] is not None
                            for step in result["path"][1:]))

    def test_sensitivity(self):
        result = queries.sensitivity(self.session, {"path": "top.q"})
        sources = paths([item["node"] for item in result["sources"]])
        self.assertIn("top.clk", sources)

    def test_constant_drivers_empty(self):
        result = queries.constant_drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertEqual(result["constants"], [])

    def test_comb_loops_empty(self):
        self.assertEqual(queries.comb_loops(self.session)["loops"], [])

    def test_registers(self):
        result = queries.registers(self.session)
        self.assertIn("top.q", paths(result["nodes"]))

    def test_node_detail(self):
        found = queries.find(self.session, pattern="top.u_mid.i1")
        node_id = found["nodes"][0]["id"]
        detail = queries.node(self.session, target={"id": node_id})
        self.assertEqual(detail["node"]["path"], "top.u_mid.i1")
        self.assertGreaterEqual(len(detail["out_edges"]), 1)

    def test_drivers_wire_range(self):
        result = queries.drivers(self.session,
                                 {"path": "top.u_mid.o0"}, range=[7, 0])
        self.assertGreaterEqual(len(result["bits"]), 1)
        for item in result["bits"]:
            hi, lo = item["bounds"]
            self.assertGreaterEqual(hi, lo)

    def test_drivers_id_target(self):
        found = queries.find(self.session, pattern="top.u_mid.o0")
        result = queries.drivers(self.session,
                                 {"id": found["nodes"][0]["id"]}, dedup=True)
        self.assertGreaterEqual(len(result["drivers"]), 1)

    def test_drivers_match_cli(self):
        binary = os.environ["SLANG_NETLIST_BIN"]
        completed = subprocess.run(
            [binary, str(FIXTURES / "basic.sv"),
             "--drivers", "top.u_mid.o0", "--format", "json"],
            capture_output=True, text=True, check=True)
        cli = json.loads(completed.stdout)
        result = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        query_paths = [item["driver"]["path"] for item in result["bits"]]
        self.assertEqual(len(cli), len(result["bits"]))
        for entry in cli:
            self.assertIn(entry["driver"].split()[-1], query_paths)


if __name__ == "__main__":
    unittest.main()
