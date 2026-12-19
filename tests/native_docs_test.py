#!/usr/bin/env python3
"""Check generated SDK navigation, local assets, escaping and broken links."""
import importlib.util
import tempfile
import unittest
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import unquote, urlsplit

SPEC = importlib.util.spec_from_file_location(
    "native_docs", Path(__file__).resolve().parents[1] / "tools/build_native_docs.py")
docs = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(docs)


class Links(HTMLParser):
    def __init__(self):
        super().__init__()
        self.targets = []
        self.scripts = []

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if "href" in values:
            self.targets.append(values["href"])
        if "src" in values:
            self.targets.append(values["src"])
        if tag == "script":
            self.scripts.append(values.get("src"))


class NativeDocsTest(unittest.TestCase):
    def fixture(self, root):
        (root / "docs").mkdir()
        for name, label in docs.PAGES:
            (root / "docs" / name).write_text(
                f"# {label}\n\n[Overview](NATIVE_SDK.md)\n\n"
                "```cpp\n<script>alert(1)</script>\n```\n", encoding="utf-8")
        (root / "LICENSE.PLUGIN-API").write_text("license bytes")
        overview = root / "docs/NATIVE_SDK.md"
        overview.write_text(overview.read_text() +
                            "\n[License](../LICENSE.PLUGIN-API)\n")

    def test_offline_site_has_resolving_links_and_escaped_examples(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.fixture(root)
            output = root / "site"
            docs.Builder(root, output).build()
            pages = list(output.glob("*.html"))
            self.assertEqual(len(pages), len(docs.PAGES))
            for page in pages:
                text = page.read_text()
                parsed = Links()
                parsed.feed(text)
                self.assertEqual(parsed.scripts, ["search.js"])
                self.assertIn("&lt;script&gt;alert(1)&lt;/script&gt;", text)
                for target in parsed.targets:
                    parts = urlsplit(target)
                    self.assertFalse(parts.scheme)
                    if parts.path:
                        self.assertTrue((page.parent / unquote(parts.path)).is_file(), target)
            self.assertEqual((output / "files/LICENSE.PLUGIN-API").read_text(), "license bytes")

    def test_missing_and_unsafe_links_fail_build(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.fixture(root)
            builder = docs.Builder(root, root / "site")
            for target in ("missing.md", "../../outside.md", "javascript:alert"):
                with self.subTest(target=target), self.assertRaises(ValueError):
                    builder.inline(f"[bad]({target})")
            with self.assertRaises(ValueError):
                docs.Builder(root, root).build()

    def test_repository_docs_build(self):
        with tempfile.TemporaryDirectory() as temporary:
            docs.Builder(docs.ROOT, Path(temporary)).build()

    def test_api_table_keeps_code_alternatives_in_one_cell(self):
        self.assertEqual(docs.table_cells("| `a|b` | one\\|two |"),
                         [" `a|b` ", " one|two "])
        self.assertEqual(docs.table_cells(r"| `\n` | `C:\mods` |"),
                         [r" `\n` ", r" `C:\mods` "])


if __name__ == "__main__":
    unittest.main()
