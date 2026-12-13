"""AST-level queries: ports, parameters, connections, hierarchy."""

import tempfile
import unittest
from pathlib import Path

import pyslang_netlist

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

    def test_ports_include_node_ref(self):
        result = queries.ports(self.session, instance="top.u_mid")
        for item in result["ports"]:
            self.assertIsNotNone(item["node"])
            self.assertEqual(item["node"]["path"], item["path"])
            self.assertEqual(item["node"]["kind"], "Port")

    def test_params_is_local(self):
        result = queries.params(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["params"]}
        self.assertFalse(by_name["W"]["is_local"])
        self.assertNotIn("is_local_param", by_name["W"])

    def test_ports_graph_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "netlist.json"
            path.write_text(
                pyslang_netlist.NetlistSerializer.serialize(self.session.graph))
            session = DesignSession.build([], load_netlist=str(path))
            result = queries.ports(session)
            by_name = {item["name"]: item for item in result["ports"]}
            self.assertEqual(set(by_name), {"clk", "q"})
            self.assertEqual(by_name["q"]["width"], 8)
            self.assertIsNone(by_name["q"]["type"])
            self.assertIsNotNone(by_name["q"]["node"])
            self.assertFalse(session.ast_available)

    def test_hierarchy_includes_generate(self):
        session = DesignSession.build([str(FIXTURES / "generate.sv")])
        result = queries.hierarchy(session)
        found = {item["path"] for item in result["instances"]}
        self.assertIn("gtop", found)
        self.assertIn("gtop.g[0].u", found)
        self.assertIn("gtop.g[1].u", found)
        entry = next(item for item in result["instances"]
                     if item["path"] == "gtop.g[0].u")
        self.assertEqual(entry["definition"], "gleaf")
        self.assertEqual(entry["depth"], 1)

    def test_generate_instance_queries(self):
        session = DesignSession.build([str(FIXTURES / "generate.sv")])
        ports = queries.ports(session, instance="gtop.g[0].u")
        self.assertEqual({item["name"] for item in ports["ports"]},
                         {"a", "b", "y"})
        conns = queries.connections(session, instance="gtop.g[0].u")
        by_port = {item["port"]: item for item in conns["connections"]}
        self.assertEqual(by_port["a"]["actual"], "x")
        params = queries.params(session, instance="gtop.g[0].u")
        by_name = {item["name"]: item for item in params["params"]}
        self.assertIn("WIDTH", by_name)

    def test_interface_ports(self):
        session = DesignSession.build(
            ["--allow-toplevel-iface-ports",
             str(FIXTURES / "interface_port.sv")])
        top_ports = {item["name"]: item for item in
                     queries.ports(session, instance="top")["ports"]}
        self.assertIsNone(top_ports["ext"]["direction"])
        self.assertIsNone(top_ports["ext"]["width"])
        self.assertIsNone(top_ports["ext"]["node"])
        self.assertIn("bus_if", top_ports["ext"]["type"])
        child_ports = {item["name"]: item for item in
                       queries.ports(session,
                                     instance="top.u_child")["ports"]}
        self.assertIsNone(child_ports["bus"]["direction"])
        conns = {item["port"]: item for item in
                 queries.connections(session,
                                     instance="top.u_child")["connections"]}
        self.assertIsNone(conns["bus"]["direction"])
        self.assertIsNotNone(conns["bus"]["iface"])


if __name__ == "__main__":
    unittest.main()
