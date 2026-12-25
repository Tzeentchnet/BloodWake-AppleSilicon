"""Text the project prints must not send the reader to a document that isn't here.

Upstream's working notes (docs/TOOLKIT_ISSUES.md, docs/day1/... and others) were
never published. Source comments still cite them, which docs/UPSTREAM_BASELINE.md
explains, but messages and --help text must name something the reader can open.
"""
import ast
from pathlib import Path
import re
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]
DOCUMENT = re.compile(r"(?:[\w.-]+/)*[\w.-]+\.md\b")
C_TOKEN = re.compile(r'"(?:\\.|[^"\\\n])*"|/\*.*?\*/|//[^\n]*', re.S)
CMAKE_TOKEN = re.compile(r'"(?:\\.|[^"\\])*"|#[^\n]*', re.S)


def python_text(source):
    return [node.value for node in ast.walk(ast.parse(source))
            if isinstance(node, ast.Constant) and isinstance(node.value, str)]


def quoted_text(source, token):
    return [text for text in token.findall(source) if text.startswith('"')]


def missing_documents(texts):
    return sorted({name for text in texts for name in DOCUMENT.findall(text)
                   if not (ROOT / name).is_file()})


class MessageReferenceTests(unittest.TestCase):
    def tracked(self, *patterns):
        listed = subprocess.run(
            ["git", "ls-files", "-z", "--", *patterns],
            cwd=ROOT, check=True, capture_output=True, text=True).stdout
        files = [name for name in listed.split("\0") if name]
        self.assertTrue(files, patterns)
        return files

    def check(self, files, read):
        for name in files:
            with self.subTest(file=name):
                source = (ROOT / name).read_text(encoding="utf-8")
                self.assertEqual(missing_documents(read(source)), [])

    def test_python_tools_name_only_documents_in_the_repository(self):
        self.check(self.tracked("tools/*.py", "tools/*.pyw"), python_text)

    def test_cmake_messages_name_only_documents_in_the_repository(self):
        self.check(self.tracked("CMakeLists.txt"),
                   lambda source: quoted_text(source, CMAKE_TOKEN))

    def test_native_messages_name_only_documents_in_the_repository(self):
        # bw_fixes.def is upstream's file, byte for byte, and its references
        # are never printed.
        self.check(self.tracked("src/*.c", "src/*.h", "src/*.m"),
                   lambda source: quoted_text(source, C_TOKEN))

    def test_comments_are_not_mistaken_for_messages(self):
        self.assertEqual(quoted_text('/* "a.md" */ f("b.md"); // "c.md"', C_TOKEN),
                         ['"b.md"'])
        self.assertEqual(quoted_text('# "a.md"\nmessage("b.md")', CMAKE_TOKEN),
                         ['"b.md"'])


if __name__ == "__main__":
    unittest.main()
