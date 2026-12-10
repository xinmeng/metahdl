"""Bindings required by the shell/server query layer."""

import unittest
from pathlib import Path

import pyslang
import pyslang_netlist

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def build_graph():
    tree = pyslang.syntax.SyntaxTree.fromFile(str(FIXTURES / "basic.sv"))
    compilation = pyslang.ast.Compilation()
    compilation.addSyntaxTree(tree)
    assert not any(d.isError() for d in compilation.getAllDiagnostics())
    pyslang_netlist.VisitAll().run(compilation)
    compilation.freeze()
    manager = pyslang.analysis.AnalysisManager()
    manager.analyze(compilation)
    compilation.unfreeze()
    graph = pyslang_netlist.NetlistGraph()
    graph.build(compilation, manager)
    return compilation, graph


class NetlistBindingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.compilation, cls.graph = build_graph()

    def test_find_node_by_id(self):
        nodes = self.graph.find_nodes("top.u_mid.o0")
        self.assertGreaterEqual(len(nodes), 1)
        node = nodes[0]
        again = self.graph.find_node_by_id(node.ID)
        self.assertIsNotNone(again)
        self.assertEqual(again.ID, node.ID)

    def test_node_path_and_source_location(self):
        nodes = self.graph.find_nodes("top.u_mid.o0")
        node = nodes[0]
        self.assertEqual(node.path, "top.u_mid.o0")

        drivers = self.graph.get_bit_drivers("top.u_mid.o0")
        self.assertGreaterEqual(len(drivers), 1)
        bounds, driver = drivers[0]
        self.assertLessEqual(bounds.lower, bounds.upper)
        self.assertTrue(driver.out_edges)
        edge = driver.out_edges[0]
        self.assertIsNotNone(edge.source)
        self.assertIsNotNone(edge.target)
        self.assertTrue(hasattr(edge, "edge_kind"))

    def test_file_table(self):
        self.assertGreaterEqual(self.graph.file_table.size, 1)
        names = {
            self.graph.file_table.get_filename(i)
            for i in range(self.graph.file_table.size)
        }
        self.assertTrue(any(name.endswith("basic.sv") for name in names))

    def test_filter_nodes_and_source_location(self):
        states = self.graph.filter_nodes(pyslang_netlist.NodeKind.State)
        self.assertTrue(any(n.path == "top.q" for n in states))
        for node in states:
            if node.path == "top.q":
                self.assertIsNotNone(node.get_source_location())
                break

    def test_comb_loops_empty(self):
        self.assertEqual(pyslang_netlist.CombLoops(self.graph).get_all_loops(), [])

    def test_serializer_roundtrip(self):
        text = pyslang_netlist.NetlistSerializer.serialize(self.graph)
        graph2 = pyslang_netlist.NetlistGraph()
        pyslang_netlist.NetlistSerializer.deserialize(text, graph2)
        self.assertEqual(graph2.num_nodes(), self.graph.num_nodes())
        self.assertEqual(graph2.num_edges(), self.graph.num_edges())


if __name__ == "__main__":
    unittest.main()
