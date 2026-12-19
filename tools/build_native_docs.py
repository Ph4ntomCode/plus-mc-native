#!/usr/bin/env python3
"""Build the native SDK's standalone HTML documentation with no dependencies."""
import argparse
import html
import re
import shutil
from pathlib import Path
from urllib.parse import quote, unquote, urlsplit

ROOT = Path(__file__).resolve().parents[1]
PAGES = (
    ("NATIVE_SDK.md", "Overview"),
    ("NATIVE_SDK_AUTHORING.md", "Write a mod"),
    ("PLUGIN_API.md", "API reference"),
    ("PLUGIN_ABI_POLICY.md", "ABI policy"),
    ("NATIVE_API_COVERAGE.md", "API coverage"),
    ("MOD_DISTRIBUTION.md", "Signed packages"),
    ("PLUGIN_ACCEPTANCE.md", "Acceptance"),
)
STYLE = """
:root{color-scheme:light dark;font:17px/1.65 system-ui,sans-serif}
body{max-width:1200px;margin:auto;padding:24px;display:grid;grid-template-columns:190px minmax(0,1fr);gap:36px}
nav{position:sticky;top:24px;align-self:start}nav a{display:block;margin:8px 0}
input{box-sizing:border-box;max-width:100%;padding:8px}main{min-width:0}
a{color:#287abd}pre{padding:16px;background:#8882;overflow:auto;border-radius:6px}
code{font-size:.9em}table{display:block;overflow:auto;border-collapse:collapse}
th,td{border:1px solid #8887;padding:8px;vertical-align:top;min-width:110px}
blockquote{border-left:3px solid #888;padding-left:16px;margin-left:0}
.search-status{font-size:.85em}mark{background:#ffda68;color:#111}
@media(max-width:740px){body{display:block}nav{position:static}nav a{display:inline-block;margin-right:16px}}
"""
SEARCH = """
const field=document.querySelector('#search');
const status=document.querySelector('.search-status');
field.addEventListener('input',()=>{
  document.querySelectorAll('mark').forEach(m=>m.replaceWith(document.createTextNode(m.textContent)));
  document.querySelector('main').normalize();
  const q=field.value.trim().toLocaleLowerCase();
  if(!q){status.textContent='';return;}
  const walker=document.createTreeWalker(document.querySelector('main'),NodeFilter.SHOW_TEXT);
  const nodes=[];while(walker.nextNode())nodes.push(walker.currentNode);
  let count=0;
  for(const node of nodes){
    const text=node.textContent;const lower=text.toLocaleLowerCase();
    let start=0,pos=lower.indexOf(q);if(pos<0)continue;
    const fragment=document.createDocumentFragment();
    while(pos>=0){fragment.append(text.slice(start,pos));const mark=document.createElement('mark');
      mark.textContent=text.slice(pos,pos+q.length);fragment.append(mark);count++;
      start=pos+q.length;pos=lower.indexOf(q,start);}
    fragment.append(text.slice(start));node.replaceWith(fragment);
  }
  status.textContent=count+' matches on this page';
});
"""


def slug(text):
    return re.sub(r"[^\w -]", "", text.lower()).replace(" ", "-")


def table_cells(row):
    cells, current, quoted = [], [], False
    text = row.strip()
    if text.startswith("|"):
        text = text[1:]
    if text.endswith("|"):
        text = text[:-1]
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\\" and index + 1 < len(text) and text[index + 1] == "|":
            current.append("|"); index += 2; continue
        if char == "`":
            quoted = not quoted
        if char == "|" and not quoted:
            cells.append("".join(current)); current = []
        else:
            current.append(char)
        index += 1
    cells.append("".join(current))
    return cells


class Builder:
    def __init__(self, root, output):
        self.root = root.resolve()
        self.docs = self.root / "docs"
        self.output = output.resolve()
        self.names = {name: ("index.html" if i == 0 else Path(name).stem + ".html")
                      for i, (name, _) in enumerate(PAGES)}
        self.assets = {}

    def href(self, target):
        parts = urlsplit(target)
        if parts.scheme or parts.netloc:
            if parts.scheme not in ("https", "http", "mailto"):
                raise ValueError(f"unsafe documentation link: {target}")
            return target
        if not parts.path:
            return target
        source = (self.docs / unquote(parts.path)).resolve()
        if not source.is_relative_to(self.root) or not source.is_file():
            raise ValueError(f"missing or external documentation file: {target}")
        relative = source.relative_to(self.docs) if source.is_relative_to(self.docs) else None
        if relative is not None and str(relative) in self.names:
            destination = self.names[str(relative)]
        else:
            destination = "files/" + source.relative_to(self.root).as_posix()
            self.assets[destination] = source
        return quote(destination, safe="/") + ("#" + parts.fragment if parts.fragment else "")

    def inline(self, text):
        # Escape first; protect code spans so code cannot become active markup.
        saved = []
        def protect(match):
            saved.append("<code>" + html.escape(match[1]) + "</code>")
            return f"\x00{len(saved) - 1}\x00"
        text = re.sub(r"`([^`]+)`", protect, text)
        text = html.escape(text)
        def link(match):
            href = self.href(html.unescape(match[2]))
            return '<a href="' + html.escape(href, quote=True) + '">' + match[1] + '</a>'
        text = re.sub(r"\[([^]\n]+)\]\(([^)\s]+)\)", link, text)
        text = re.sub(r"\*\*(.+?)\*\*", r"<strong>\1</strong>", text)
        text = re.sub(r"(?<!\*)\*([^*]+)\*(?!\*)", r"<em>\1</em>", text)
        return re.sub(r"\x00(\d+)\x00", lambda m: saved[int(m[1])], text)

    def render(self, source):
        lines = source.splitlines()
        result, paragraph = [], []
        seen = {}
        def flush():
            if paragraph:
                result.append("<p>" + self.inline(" ".join(paragraph)) + "</p>")
                paragraph.clear()
        i = 0
        while i < len(lines):
            line = lines[i]
            if not line.strip():
                flush(); i += 1; continue
            if line.startswith("```"):
                flush(); code = []; i += 1
                while i < len(lines) and not lines[i].startswith("```"):
                    code.append(lines[i]); i += 1
                result.append("<pre><code>" + html.escape("\n".join(code)) + "</code></pre>")
                i += 1; continue
            heading = re.match(r"^(#{1,6}) (.+)$", line)
            if heading:
                flush(); level = len(heading[1]); anchor = slug(heading[2])
                count = seen.get(anchor, 0); seen[anchor] = count + 1
                anchor += f"-{count}" if count else ""
                result.append(f'<h{level} id="{html.escape(anchor, quote=True)}">' +
                              self.inline(heading[2]) + f"</h{level}>")
                i += 1; continue
            if line.startswith("|") and i + 1 < len(lines) and re.match(r"^\|[ :|+-]+$", lines[i + 1]):
                flush(); rows = [line]; i += 2
                while i < len(lines) and lines[i].startswith("|"):
                    rows.append(lines[i]); i += 1
                result.append("<table>")
                for n, row in enumerate(rows):
                    tag = "th" if n == 0 else "td"
                    result.append("<tr>" + "".join(f"<{tag}>" + self.inline(cell.strip()) +
                                  f"</{tag}>" for cell in table_cells(row)) + "</tr>")
                result.append("</table>"); continue
            item = re.match(r"^(?:- |\d+\. )(.+)$", line)
            if item:
                flush(); ordered = line[0].isdigit(); tag = "ol" if ordered else "ul"
                result.append(f"<{tag}>")
                while i < len(lines):
                    match = re.match(r"^(?:- |\d+\. )(.+)$", lines[i])
                    if not match: break
                    body = [match[1]]; i += 1
                    while i < len(lines) and lines[i].startswith("  "):
                        body.append(lines[i].strip()); i += 1
                    result.append("<li>" + self.inline(" ".join(body)) + "</li>")
                result.append(f"</{tag}>"); continue
            paragraph.append(line.strip()); i += 1
        flush()
        return "\n".join(result)

    def build(self):
        if self.output == self.root or self.root.is_relative_to(self.output):
            raise ValueError("output must not contain the repository")
        for name, _ in PAGES:
            if not (self.docs / name).is_file():
                raise ValueError(f"documentation input missing: {name}")
        self.output.mkdir(parents=True, exist_ok=True)
        nav = ''.join('<a href="' + self.names[name] + '">' + html.escape(label) + '</a>'
                      for name, label in PAGES)
        for name, label in PAGES:
            body = self.render((self.docs / name).read_text(encoding="utf-8"))
            document = ('<!doctype html><html lang="en"><meta charset="utf-8">'
                        '<meta name="viewport" content="width=device-width,initial-scale=1">'
                        '<title>' + html.escape(label) + ' · PlusMC native SDK</title>'
                        '<link rel="stylesheet" href="site.css"><body><nav aria-label="SDK pages">'
                        '<strong>PlusMC native SDK</strong>' + nav +
                        '<label for="search">Find on page</label><input id="search" type="search">'
                        '<p class="search-status" aria-live="polite"></p></nav><main>' + body +
                        '</main><script src="search.js"></script></body></html>\n')
            (self.output / self.names[name]).write_text(document, encoding="utf-8")
        for destination, source in self.assets.items():
            target = self.output / destination
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, target)
        (self.output / "site.css").write_text(STYLE, encoding="utf-8")
        (self.output / "search.js").write_text(SEARCH, encoding="utf-8")
        print(f"Built {len(PAGES)} SDK pages and {len(self.assets)} linked files in {self.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        Builder(ROOT, args.output).build()
    except (OSError, ValueError) as error:
        parser.exit(1, f"native docs: {error}\n")


if __name__ == "__main__":
    main()
