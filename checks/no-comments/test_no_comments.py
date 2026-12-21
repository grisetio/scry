#!/usr/bin/env python3
from __future__ import annotations

from pathlib import Path
import tempfile
import unittest

import check_no_comments as cnc


class TestPythonLexer(unittest.TestCase):
    def test_detects_comments_and_ignores_shebang_and_strings(self) -> None:
        src = (
            "#!/usr/bin/env python3\n"
            'url = "https://example.com/#frag"\n'
            'doc = """\n'
            "# not a comment inside docstring\n"
            '"""\n'
            "x = 1  # trailing comment\n"
            "# standalone comment\n"
        )
        spans = cnc.scan_python(src)
        self.assertEqual([s.line for s in spans], [6, 7])
        self.assertEqual([s.text for s in spans], ["# trailing comment", "# standalone comment"])

    def test_shebang_only_ignored_on_line_one_col_zero(self) -> None:
        src = "\n#!/usr/bin/env python3\n"
        spans = cnc.scan_python(src)
        self.assertEqual([s.line for s in spans], [2])


class TestNixLexer(unittest.TestCase):
    def test_strings_interpolations_and_comments(self) -> None:
        src = (
            "{\n"
            '  url = "https://example.com/#anchor /* not comment */";\n'
            '  esc = "quote \\" # still string";\n'
            "  interp = \"val ${ /* inside interp */ toString 1 }\";\n"
            "  multi = ''\n"
            "    # inside indented string\n"
            "    /* also inside indented string */\n"
            "    ''${not_interp # still string}\n"
            "    '''still string # nope\n"
            "    ''\\n# still string\n"
            "    $${not_interp # still string}\n"
            "    ${ # comment in indented interp\n"
            '      "ok"\n'
            "    }\n"
            "  '';\n"
            "  # real line comment\n"
            "  /* real\n"
            "     block comment */\n"
            "}\n"
        )
        spans = cnc.scan_nix(src)
        self.assertEqual([s.line for s in spans], [4, 12, 16, 17])
        self.assertEqual(spans[0].text, "/* inside interp */")
        self.assertEqual(spans[1].text, "# comment in indented interp")
        self.assertEqual(spans[2].text, "# real line comment")
        self.assertTrue(spans[3].text.startswith("/* real"))


class TestShellLexer(unittest.TestCase):
    def test_shell_false_positives_and_real_comments(self) -> None:
        src = (
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            'echo "https://example.com/#frag"\n'
            "echo '# single quoted'\n"
            "echo $'ansi \\'# still string'\n"
            "echo \\#escaped\n"
            "echo foo#midword\n"
            "echo ${#arr[@]} ${var#prefix} ${var##*/} $#\n"
            "echo $(( 16#ff + 1 ))\n"
            "cat <<'EOF'\n"
            "# inside single-quoted heredoc\n"
            "EOF\n"
            "cat <<-END # comment on heredoc line\n"
            "\t# inside indented heredoc\n"
            "\tEND\n"
            "x=$(echo ok # comment inside cmdsub\n"
            ")\n"
            "echo hi; # comment after semicolon\n"
            "# real shell comment\n"
        )
        spans = cnc.scan_shell(src)
        self.assertEqual([s.line for s in spans], [13, 16, 18, 19])
        self.assertEqual(
            [s.text for s in spans],
            [
                "# comment on heredoc line",
                "# comment inside cmdsub",
                "# comment after semicolon",
                "# real shell comment",
            ],
        )

    def test_here_string_not_treated_as_heredoc(self) -> None:
        src = (
            'grep -q foo <<<"bar"\n'
            "# caught after here-string\n"
        )
        spans = cnc.scan_shell(src)
        self.assertEqual([s.line for s in spans], [2])


class TestRustLexer(unittest.TestCase):
    def test_rust_strings_raw_lifetimes_attributes_and_nested_comments(self) -> None:
        src = (
            "#![allow(dead_code)]\n"
            "#[derive(Debug)]\n"
            "struct S<'a> { s: &'a str }\n"
            'const U: &str = "https://example.com//x /* y */";\n'
            'const R: &str = r#"raw // not comment /* nope */ "quote""#;\n'
            'const BR: &[u8] = br##"byte raw // # nope"##;\n'
            "const C: char = '/';\n"
            "const Q: char = '\\'';\n"
            "/// doc comment\n"
            "/* outer /* inner */ still outer */\n"
            "fn f() {} // trailing\n"
        )
        spans = cnc.scan_rust(src)
        self.assertEqual([s.line for s in spans], [9, 10, 11])
        self.assertEqual(spans[0].text, "/// doc comment")
        self.assertEqual(spans[1].text, "/* outer /* inner */ still outer */")
        self.assertEqual(spans[2].text, "// trailing")


class TestCLexer(unittest.TestCase):
    def test_c_objc_preprocessor_and_comments(self) -> None:
        src = (
            "#include <stdio.h>\n"
            "#import <Foundation/Foundation.h>\n"
            '#define URL "https://example.com//path"\n'
            'NSString *s = @"/* not a comment */";\n'
            "char c = '/';\n"
            "#ifdef DEBUG\n"
            "int x = 1; // line comment\n"
            "/* block\n"
            "   comment */\n"
            "#endif\n"
        )
        spans = cnc.scan_c(src)
        self.assertEqual([s.line for s in spans], [7, 8])
        self.assertEqual(spans[0].text, "// line comment")
        self.assertTrue(spans[1].text.startswith("/* block"))


class TestLuaLexer(unittest.TestCase):
    def test_lua_strings_long_brackets_and_comments(self) -> None:
        src = (
            'local u = "https://example.com/--not"\n'
            "local b = [=[-- not a comment\n"
            "--[[ also not ]]=]\n"
            "local t = a[b[1]]\n"
            "-- line comment\n"
            "--[==[\n"
            "multiline comment ]=]\n"
            "]==]\n"
        )
        spans = cnc.scan_lua(src)
        self.assertEqual([s.line for s in spans], [5, 6])
        self.assertEqual(spans[0].text, "-- line comment")
        self.assertTrue(spans[1].text.startswith("--[==["))


class TestJsLexer(unittest.TestCase):
    def test_js_strings_templates_regexes_and_comments(self) -> None:
        src = (
            "#!/usr/bin/env node\n"
            'const u = "https://example.com//a/*b*/";\n'
            "const re = /https?:\\/\\//gi;\n"
            "const re2 = /[/*]+/;\n"
            "const ratio = a / b / c;\n"
            "const t = `url // not ${ /* in template */ 1 } /* not */`;\n"
            "// real line comment\n"
            "/* real block */\n"
        )
        spans = cnc.scan_js(src)
        self.assertEqual([s.line for s in spans], [6, 7, 8])
        self.assertEqual(spans[0].text, "/* in template */")
        self.assertEqual(spans[1].text, "// real line comment")
        self.assertEqual(spans[2].text, "/* real block */")


class TestHclLexer(unittest.TestCase):
    def test_hcl_strings_heredocs_and_comments(self) -> None:
        src = (
            'url = "https://example.com/#x //y"\n'
            "script = <<-EOF\n"
            "  # inside heredoc\n"
            "  // inside heredoc\n"
            "  /* inside heredoc */\n"
            "  EOF\n"
            "# hash comment\n"
            "// slash comment\n"
            "/* block comment */\n"
        )
        spans = cnc.scan_hcl(src)
        self.assertEqual([s.line for s in spans], [7, 8, 9])


class TestElispAndKanataLexers(unittest.TestCase):
    def test_elisp_chars_strings_and_comments(self) -> None:
        src = (
            '(setq s "; not a comment")\n'
            "(setq c ?\\;)\n"
            "(setq d ?;)\n"
            "(setq ok? t) ; real comment\n"
            ";; full line comment\n"
        )
        spans = cnc.scan_elisp(src)
        self.assertEqual([s.line for s in spans], [4, 5])

    def test_kanata_semicolon_key_and_comments(self) -> None:
        src = (
            "(defsrc\n"
            "  a s d f ; '\n"
            ")\n"
            ";; kanata line comment\n"
            "#| nested #| block |# comment |#\n"
        )
        spans = cnc.scan_kanata(src)
        self.assertEqual([s.line for s in spans], [4, 5])


class TestYamlAndTomlLexers(unittest.TestCase):
    def test_yaml_anchors_quotes_blocks_and_comments(self) -> None:
        src = (
            "keys:\n"
            "  - &user_a age1pq1abc\n"
            "url: https://example.com/#frag\n"
            'quoted: "# not a comment"\n'
            "single: '# also not ''#'' comment'\n"
            "script: |- # header comment\n"
            "  #!/usr/bin/env bash\n"
            "  # inside block scalar\n"
            "# real yaml comment\n"
            "after: *user_a  # trailing comment\n"
        )
        spans = cnc.scan_yaml(src)
        self.assertEqual([s.line for s in spans], [6, 9, 10])
        self.assertEqual(spans[0].text, "# header comment")
        self.assertEqual(spans[1].text, "# real yaml comment")
        self.assertEqual(spans[2].text, "# trailing comment")

    def test_yaml_quotes_inside_plain_scalars_do_not_hide_comments(self) -> None:
        src = (
            "msg: don't panic\n"
            "key: v # real comment\n"
            "other: it's # c2\n"
            'plain_dq: x"y # c3\n'
            'anchored: &a "# not a comment"\n'
            'tagged: !!str "# also not a comment"\n'
            'flow: {"#k":"#v", x: don\'t} # c4\n'
        )
        spans = cnc.scan_yaml(src)
        self.assertEqual([s.line for s in spans], [2, 3, 4, 7])
        self.assertEqual(
            [s.text for s in spans],
            ["# real comment", "# c2", "# c3", "# c4"],
        )

    def test_toml_strings_and_comments(self) -> None:
        src = (
            'url = "https://example.com/#anchor"\n'
            "lit = '# literal'\n"
            'multi = """\n'
            "# inside multiline\n"
            '"""\n'
            "key = 1 # trailing toml comment\n"
            "# full line toml comment\n"
        )
        spans = cnc.scan_toml(src)
        self.assertEqual([s.line for s in spans], [6, 7])


class TestMakeAndJustLexers(unittest.TestCase):
    def test_make_escaped_hash_and_comments(self) -> None:
        src = (
            "VAL := foo\\#bar\n"
            "# make comment\n"
            "all:\n"
            '\t@echo "ok # string"\n'
            "\t# recipe comment\n"
        )
        spans = cnc.scan_make(src)
        self.assertEqual([s.line for s in spans], [2, 5])

    def test_just_doc_attr_shebang_and_comments(self) -> None:
        src = (
            '[doc("Build target #1")]\n'
            "build:\n"
            "    nix build --dry-run .#pkg 'git+file://{{justfile_directory()}}#out'\n"
            "\n"
            '[doc("Shebang recipe")]\n'
            'run user="ubuntu":\n'
            "    #!/usr/bin/env bash\n"
            '    grep "^# public key" /tmp/k\n'
            "    # comment inside shebang recipe\n"
            "\n"
            "# top-level just comment\n"
            "clean:\n"
            "    # comment inside linewise recipe\n"
            "    rm -rf /tmp/x\n"
        )
        spans = cnc.scan_just(src)
        self.assertEqual([s.line for s in spans], [9, 11, 13])


class TestExemptionsAndWalk(unittest.TestCase):
    def test_sops_fixtures_and_non_code_exemptions(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "secrets").mkdir()
            (root / "secrets" / "app.yaml").write_text("# secret comment\nfoo: bar\n", encoding="utf-8")
            (root / "enc.yaml").write_text(
                "# encrypted file comment\n"
                "token: ENC[AES256_GCM,data:abc]\n"
                "sops:\n"
                "  mac: ENC[AES256_GCM,data:def]\n",
                encoding="utf-8",
            )
            (root / "sub" / "fixtures").mkdir(parents=True)
            (root / "sub" / "fixtures" / "sample.py").write_text("# fixture comment\n", encoding="utf-8")
            (root / "README.md").write_text("# heading\n", encoding="utf-8")
            (root / ".terraform.lock.hcl").write_text("# auto generated\n", encoding="utf-8")
            (root / "clean.nix").write_text("{ a = 1; }\n", encoding="utf-8")
            (root / "script").write_text("#!/usr/bin/env bash\necho ok\n", encoding="utf-8")
            (root / "dirty.py").write_text("x = 1  # bad\n", encoding="utf-8")
            (root / "config.winget").write_text("# winget comment\nproperties:\n  a: 1\n", encoding="utf-8")

            checked, hits = cnc.check_files(root=root, explicit_paths=[])
            self.assertEqual(checked, 4)
            self.assertEqual(
                [(h.path, h.line) for h in hits],
                [("config.winget", 1), ("dirty.py", 1)],
            )


if __name__ == "__main__":
    unittest.main()
