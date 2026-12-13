"""Macro definition, usage scan and expansion-chain queries."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class MacroQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "macros.sv")])
        cls.macros_file = str(FIXTURES / "macros.sv")

    def test_macros_list(self):
        names = {m["name"] for m in queries.macros(self.session)["macros"]}
        self.assertEqual(names, {"MAKE_ASSIGN", "NESTED_ASSIGN"})

    def test_scan_wildcard_top_level(self):
        result = queries.scan_macro_uses(self.session, pattern="MAKE_*")
        self.assertEqual(len(result["uses"]), 1)
        use = result["uses"][0]
        self.assertEqual(use["name"], "MAKE_ASSIGN")
        self.assertFalse(use["nested"])
        self.assertIn("MAKE_ASSIGN", use["call_text"])

    def test_scan_regex_and_nested(self):
        regex = queries.scan_macro_uses(self.session, pattern="MAKE_.*",
                                        match="regex", nested="only")
        self.assertEqual(len(regex["uses"]), 1)
        self.assertTrue(regex["uses"][0]["nested"])
        self.assertEqual(regex["uses"][0]["enclosing_macro"], "NESTED_ASSIGN")

        both = queries.scan_macro_uses(self.session, pattern="MAKE_*",
                                       nested="include")
        self.assertEqual(len(both["uses"]), 2)

    def test_macro_expansion_at_call_site(self):
        result = queries.macro_expansion_at(
            self.session, file=self.macros_file, line=6, column=2)
        self.assertTrue(result["is_macro"])
        self.assertEqual(result["chain"][0]["macro"], "MAKE_ASSIGN")
        self.assertIn("MAKE_ASSIGN", result["chain"][0]["call_text"])

    def test_macro_expansion_at_nested_call_site(self):
        result = queries.macro_expansion_at(
            self.session, file=self.macros_file, line=7, column=2)
        self.assertTrue(result["is_macro"])
        names = [step["macro"] for step in result["chain"]]
        self.assertIn("NESTED_ASSIGN", names)

    def test_where_on_macro_generated_node(self):
        drivers = queries.drivers(self.session, {"path": "mtop.b"})
        assignment_ids = [item["driver"]["id"] for item in drivers["bits"]
                          if item["driver"]["kind"] == "Assignment"]
        self.assertTrue(assignment_ids)
        for node_id in assignment_ids:
            result = queries.where(self.session, {"id": node_id})
            self.assertIsNotNone(result["source"])
            self.assertTrue(result["macro"])
            outer = result["macro"][-1]
            self.assertIn("ASSIGN", outer["macro"])
            self.assertTrue(outer["call_text"].startswith("`"))
            self.assertIn(outer["call_site"]["line"], (6, 7))

    def test_source_at(self):
        result = queries.source_at(self.session, file=self.macros_file,
                                   line=1)
        self.assertIn("MAKE_ASSIGN", result["text"])

    def test_print_syntax_expands_macros(self):
        result = queries.print_syntax(self.session, scope="mtop",
                                      expand_macros=True)
        self.assertIn("assign", result["text"])


if __name__ == "__main__":
    unittest.main()
