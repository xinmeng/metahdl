"""Macro metadata bindings used by the macros/scan_macro_uses queries."""

import unittest
from pathlib import Path

import pyslang

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class MacroBindingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tree = pyslang.syntax.SyntaxTree.fromFile(str(FIXTURES / "macros.sv"))

    def test_defined_macros(self):
        defs = self.tree.get_defined_macros()
        source_manager = self.tree.sourceManager
        names = {
            str(d.name.valueText)
            for d in defs
            if source_manager.isFileLoc(d.name.location)
        }
        self.assertEqual(names, {"MAKE_ASSIGN", "NESTED_ASSIGN"})

    def test_macro_refs(self):
        refs = self.tree.get_macro_refs()
        names = set()
        for ref in refs:
            kind = ref.syntax.kind
            if kind != pyslang.syntax.SyntaxKind.MacroUsage:
                continue
            names.add(str(ref.syntax.directive.valueText).removeprefix("`"))
            self.assertTrue(ref.definition.directive.location)
        self.assertIn("MAKE_ASSIGN", names)
        self.assertIn("NESTED_ASSIGN", names)


if __name__ == "__main__":
    unittest.main()
