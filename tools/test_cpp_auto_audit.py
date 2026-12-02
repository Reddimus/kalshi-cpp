"""Exercise the explicit-type audit through its command-line interface."""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("cpp_auto_audit.py")
sys.path.insert(0, str(SCRIPT.parent))
import cpp_auto_audit  # noqa: E402


class AutoAuditTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="builder-audit-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name) / "repo"
        self.root.mkdir()
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)

    def audit(self, *args):
        return subprocess.run([sys.executable, str(SCRIPT), "--repo-root", str(self.root), *args], capture_output=True, text=True, check=False)

    def test_builder_parent_does_not_hide_array_value(self):
        (self.root / "value.cpp").write_text("auto value = values[0];\n")
        result = self.audit()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("value.cpp:1", result.stderr)

    def test_builder_sources_are_not_build_artifacts(self):
        folder = self.root / "src/buildsys"
        folder.mkdir(parents=True)
        (folder / "builder.cpp").write_text("auto value = 42;\n")
        result = self.audit()
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/buildsys/builder.cpp:1", result.stderr)

    def test_conditional_scalar_initializers_are_checked(self):
        (self.root / "condition.cpp").write_text("if (auto value = compute(); value) {}\nswitch (auto value = compute(); value) {}\n} else if (auto value = compute(); value) {}\nwhile (auto value = compute()) {}\nif constexpr (auto value = compute(); value) {}\n")
        result = self.audit()
        self.assertEqual(result.returncode, 1)
        self.assertIn("condition.cpp:1", result.stderr)
        self.assertIn("condition.cpp:2", result.stderr)
        self.assertIn("condition.cpp:3", result.stderr)
        self.assertIn("condition.cpp:4", result.stderr)
        self.assertIn("condition.cpp:5", result.stderr)

    def test_lambda_is_allowed_and_deleted_source_is_skipped(self):
        source = self.root / 'lambda café.cpp'
        subprocess.run(["git", "-C", str(self.root), "config", "core.quotePath", "true"], check=True)
        source.write_text("auto value = 42;\n")
        rejected = self.audit()
        self.assertEqual(rejected.returncode, 1)
        self.assertIn(source.name + ":1", rejected.stderr)
        source.write_text("auto fn = [](int n) { return n; };\n")
        subprocess.run(["git", "-C", str(self.root), "add", "."], check=True)
        self.assertEqual(self.audit().returncode, 0)
        source.unlink()
        self.assertEqual(self.audit().returncode, 0)

    def test_nested_capture_brackets_are_allowed(self):
        (self.root / "nested.cpp").write_text('auto fn = [x = values[0], text = "]"]() { return x; };\n')
        self.assertEqual(self.audit().returncode, 0)

    def test_cpp23_lambda_specifiers_and_capture_literals_are_allowed(self):
        source = "auto fn = [n = 1'000, text = R\"tag(\" ] \")tag\"]() constexpr { return n; };\n"
        (self.root / "literal.cpp").write_text(source + "auto stateless = [] static { return 1; };\n")
        self.assertEqual(self.audit().returncode, 0)

    def test_immediately_invoked_lambdas_require_explicit_types(self):
        initializers = [
            "[]{ return 42; }()",
            "[] static { return 42; }()",
            "([] { return 42; })()",
            "(([] { return 42; }))()",
            "([&] { return values.begin() != values.end(); })()",
            "(([&] { return values.begin() != values.end(); })())",
            "[] { int pair[2]{1, 2}; auto [a, b] = pair; return a + b; }()",
            "[] { return values.begin() != values.end(); }()",
            "[] { return values.begin(); }() == values.end()",
            "[] { return std::distance(values.begin(), values.end()); }()",
            "[](int n) constexpr noexcept -> int { return n; }(42)",
            "[n = values[0]] { return n; } /* call */ ()",
            "[]\n{\n    if (true) { return 42; }\n    return 0;\n}\n()",
            '[] { const char* text = "}();"; return 42; }()',
            '[] { const char* text = R"tag(}\n(); ")tag"; return 42; }()',
            "[] { /* } */ // }\n    return 42;\n}()",
            "[] { return [] { return 42; }(); }()",
        ]
        for initializer in initializers:
            with self.subTest(initializer=initializer):
                (self.root / "lambda.cpp").write_text(f"auto value = {initializer};\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("lambda.cpp:1", result.stderr)

    def test_multiline_lambda_closures_preserve_body_literals_and_specifiers(self):
        initializers = [
            "[] static { return 42; }",
            "([] { return 42; })",
            "(([] { return 42; }))",
            "[] { int pair[2]{1, 2}; auto [a, b] = pair; return a + b; }",
            "[]() mutable noexcept { return 42; }",
            "[]() consteval -> int { return 42; }",
            "[]<typename T>(T n) constexpr noexcept -> T { return n; }",
            "[]<int N = 1 << 2>() { return N; }",
            "[]<typename T>(T n) requires true && requires { n + n; } { return n; }",
            "[]<typename T> requires true (T n) requires true { return n; }",
            "[]<typename T = decltype([] { return 42; })>() { return T{}; }",
            "[]<typename T>(T n) requires requires { n + n; } { return n; }",
            "[]\n{\n    if (true) { return 42; }\n    return 0;\n}",
            '[text = R"tag(]\n\" [)tag"]() { return text; }',
            '[] { const char* text = "}();"; return text; }',
            '[] { const char* text = R"tag(}\n(); ")tag"; return text; }',
            "[] { /* } */ // }\n    return 1'000;\n}",
            "[] { return [] { return 42; }(); }",
        ]
        for initializer in initializers:
            with self.subTest(initializer=initializer):
                (self.root / "lambda.cpp").write_text(f"auto fn = {initializer};\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_direct_iterator_returns_from_invoked_lambdas_are_allowed(self):
        for expression in ["values.begin()", "(values.begin())", "std::begin(values)", "std::next(values.begin())"]:
            for initializer in [
                f"[&] {{ return {expression}; }}()",
                f"([&] {{ return {expression}; }})()",
                f"([&] {{ return {expression}; }}())",
                f"(([&] {{ return {expression}; }})())",
            ]:
                with self.subTest(initializer=initializer):
                    (self.root / "iterator.cpp").write_text(f"auto it = {initializer};\n")
                    result = self.audit()
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_structured_binding_declarations_remain_allowed(self):
        declarations = [
            "auto [a, b] = pair;",
            "const auto& [a, b] = pair;",
            "if (auto [a, b] = pair; a) {}",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "binding.cpp").write_text("int pair[2]{1, 2};\n" + declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_exemptions_in_literals_and_comments_do_not_hide_values(self):
        sources = [
            'auto value = std::string("values.begin(");',
            'auto value = std::string("auto-ok");',
            'auto value = std::string("auto [a, b] = pair;");',
            'auto value = std::string("[] { return 42; }");',
            'auto value = 42; // values.begin(',
            'auto /* declaration */ value = 42;',
            '/* auto [a, b] = pair; */ auto value = 42;',
            'auto value = 42; // [] { return 42; }',
            'auto value = [] {\n    // auto-ok: an inner line only\n    return 42;\n}();',
            'auto value = 42; /* auto [a, b] = pair; */',
            'auto value = [] { const char* text = "auto-ok"; return 42; }();',
            'auto value = [] { const char* text = "auto [a, b] = pair;"; return 42; }();',
            'auto value = [] { const char* text = R"tag(// auto-ok)tag"; return 42; }();',
            'auto value = [] { /* auto [a, b] = pair; */ return 42; }();',
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "scope.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("scope.cpp:1", result.stderr)

    def test_explicit_comment_opt_outs_remain_allowed(self):
        sources = [
            'auto value = 42; // auto-ok: generated contract',
            '/* auto-ok: generated contract */ auto value = 42;',
            'auto value = 42; /* auto-ok: generated contract */',
            'auto value = 42; /* auto-ok: generated\ncontract */',
            'auto value = [] { return 42; }(); // auto-ok: scalar result',
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "scope.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_multiline_literals_and_comments_are_not_declarations(self):
        (self.root / "scope.cpp").write_text(
            'const char* text = R"tag(\nauto ignored = 42;\n\vauto ignored = 42;\f)tag";\n'
            '/*\nauto ignored = 42;\n*/\n'
            'auto fn = /* capture follows */ [] { return 42; };\n'
            'auto it = values.begin();\n'
        )
        result = self.audit()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_multiline_initializers_keep_original_declaration_lines(self):
        source = (
            'const char* label = "café";\r\n'
            'auto fn =\r\n'
            '    [] static { return 42; };\r\n'
            'auto value =\r\n'
            '    [] static { return 42; }();\r\n'
            'auto it =\r\n'
            '    [&] { return values.begin(); }();\r\n'
        )
        (self.root / "offset.cpp").write_bytes(source.encode("utf-8"))
        result = self.audit()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertEqual(
            result.stderr,
            "cpp_auto_audit: disallowed local auto usage found\n"
            "offset.cpp:4: auto value =\n",
        )

    def test_declarators_split_after_auto_need_types(self):
        sources = [
            "auto\nsplit = compute();",
            "auto\n    split = compute();",
            "const auto&\nsplit = compute();",
            "auto\n&split = compute();",
            "decltype(auto)\nsplit = compute();",
            "auto\n// the name follows\nsplit = compute();",
            "auto\n\nsplit = compute();",
            "auto\nsplit = [] { return 42; }();",
            "int a = 0; auto\nsplit = compute();",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "split.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertEqual(
                    result.stderr.splitlines()[1:], [f"split.cpp:1: {source.splitlines()[0]}"]
                )

    def test_declarators_split_after_auto_keep_their_exceptions(self):
        sources = [
            "auto\nit = values.begin();",
            "auto\nfn = [] { return 42; };",
            "auto&\n[a, b] = pair;",
            "decltype(auto)\nit = values.begin();",
            "auto // auto-ok: split on purpose\nvalue = compute();",
            "auto fn = [](auto\n    x) { return x; };",
            "void accept(int a, auto\n    b) {}",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "split.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_later_statements_on_a_line_need_types(self):
        sources = [
            "int a = 0; auto b = compute();",
            "int a = 0; const auto& b = compute();",
            "auto it = values.begin(); auto b = compute();",
            "auto [x, y] = pair; auto b = compute();",
            "compute(); if (auto b = compute(); b) {}",
            "void f() { auto b = compute(); }",
            "if (ready) { auto b = compute(); }",
            "auto fn = [] { int a = 0; auto b = compute(); return b; };",
            "int a = 0; decltype(auto) b = compute();",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "statements.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("statements.cpp:1", result.stderr)

    def test_later_statements_on_a_line_keep_their_exceptions(self):
        sources = [
            "int a = 0; auto it = values.begin();",
            "int a = 0; auto [x, y] = pair;",
            "int a = 0; auto fn = [] { return 42; };",
            "int a = 0; auto fn =\n    [] { return 42; };",
            "int a = 0; auto b = compute(); // auto-ok: one line",
            "compute(); if (auto it = table.find(key); it != table.end()) {}",
            "} else if (auto it = table.find(key); it != table.end()) {}",
            "for (auto it = values.begin(); it != values.end(); ++it) { auto& [k, v] = *it; }",
            "std::sort(values.begin(), values.end(), [](auto a, auto b) { return a < b; });",
            "auto fn = [] { int a = 0; auto it = values.begin(); return *it; };",
            "template <auto N> struct Fixed {}; int a = 0;",
            'const char* text = "x; auto b = compute();"; int a = 0;',
            "int a = 0; /* ; auto b = compute(); */",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "statements.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_later_declarators_need_types(self):
        sources = [
            "auto a = values.begin(), b = make_it(values);",
            "auto it = values.begin(), n = values.size();",
            "for (auto it = values.begin(), n = values.size(); it != values.end(); ++it) {}",
            "auto it = values.begin(), *p = compute();",
            "auto it = values.begin(), b{compute()};",
            "auto fn = [] { return 1; }, b = compute();",
            "auto a = values.begin(),\n     b = make_it(values);",
            "auto it = table.find(key), other = make(1, 2);",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "declarators.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("declarators.cpp:1", result.stderr)

    def test_later_declarators_keep_their_exceptions(self):
        sources = [
            "auto it = values.begin(), end = values.end();",
            "for (auto it = values.begin(), end = values.end(); it != end; ++it) {}",
            "auto first = values.begin(),\n     last = values.end();",
            "auto fn = []<typename A, typename B>(A a, B b) { return a + b; };",
            "auto it = std::find(values.begin(), values.end(), 3), end = values.end();",
            "auto it = values.begin(); int a = 0, b = 1;",
            "auto it = values.begin(), end = values.end(); // first, second",
            "auto fn = []() -> std::pair<int, int> { return {1, 2}; };",
            "auto fn = [](auto t) -> std::map<int, std::vector<int>> { return t; };",
            "auto fn = []<typename T>(T t) requires std::is_same_v<T, int> { return t; };",
            "auto fn = [](int a, int b) { return a < b; };",
            "auto fn = []<typename T, typename = void>(T t) { return t; };",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "declarators.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_scalar_reference_and_pointer_declarations_require_types(self):
        declarations = [
            "auto&& value = 42;",
            "auto** value = pointers;",
            "auto*** value = &pointers;",
            "const auto&& value = 42;",
            "[[maybe_unused]] auto value = 42;",
            "alignas(8) auto value = 42;",
            "alignas(alignof(int)) auto value = 42;",
            "alignas(alignof(int) == 4 ? 8 : 16) auto value = [] { return 42; }();",
            "auto ((value)) = 42;",
            "auto (value) = [] { return 42; }();",
            "thread_local auto value = 42;",
            "static constinit auto value = 42;",
            "extern auto value = 42;",
            "auto extern value = 42;",
            "inline auto value = 42;",
            "auto*& value = pointer;",
            "auto* const* value = pointers;",
            "auto const* const* value = pointers;",
            "auto volatile* value = pointer;",
            "auto&& value = [] { return 42; }();",
            "auto** value = [] { return pointers; }();",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "prefix.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("prefix.cpp:1", result.stderr)

    def test_reference_and_pointer_exceptions_remain_allowed(self):
        declarations = [
            "auto&& fn = [] { return 42; };",
            "auto const& fn = [] { return 42; };",
            "[[maybe_unused]] auto&& fn = [] { return 42; };",
            "alignas(8) auto fn = [] { return 42; };",
            "alignas(alignof(int) == 4 ? 8 : 16) auto fn = [] { return 42; };",
            "static constinit auto fn = [] { return 42; };",
            "thread_local auto fn = [] { return 42; };",
            "auto constinit static fn = [] { return 42; };",
            "auto extern fn = [] { return 42; };",
            "auto inline fn = [] { return 42; };",
            "extern auto fn = [] { return 42; };",
            "inline auto fn = [] { return 42; };",
            "auto&& [a, b] = pair;",
            "auto const& [a, b] = pair;",
            "auto&& it = values.begin();",
            "auto* it = std::begin(pair);",
            "auto* const it = std::begin(pair);",
            "auto** it = std::begin(pointer_array);",
            "auto* volatile it = std::begin(pair);",
            "auto&& it = table.find(0);",
            "auto static it = table.find(0);",
            "auto thread_local it = table.find(0);",
            "auto const& it = table.find(0);",
            "auto (it) = table.find(0);",
            "auto ((it)) = table.find(0);",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "prefix.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_generic_parameters_are_not_local_declarations(self):
        sources = [
            "auto fn = [](\n    auto&& end) { return end; };",
            "auto fn = [](\n    auto const& end,\n    auto&& other) { return end; };",
            "auto fn = [](\n    auto&& end [[maybe_unused]]) { return end; };",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "generic.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_qualified_find_names_still_need_iterator_intent(self):
        for declaration in [
            "auto&& position = table.find(0);",
            "auto const& position = table.find(0);",
        ]:
            with self.subTest(declaration=declaration):
                (self.root / "prefix.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("prefix.cpp:1", result.stderr)

    def test_stray_quotes_in_skipped_text_do_not_hide_declarations(self):
        for message in ["this isn't code", '"unfinished message', "#error compiler's diagnostic"]:
            source = (
                "#if 0\n" + message + "\n#endif\nauto value = 42;\n"
                "char marker = 'x';\nconst char* text = \"ok\";\n"
            )
            (self.root / "quotes.cpp").write_text(source)
            result = self.audit()
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertEqual(
                result.stderr,
                "cpp_auto_audit: disallowed local auto usage found\n"
                "quotes.cpp:4: auto value = 42;\n",
            )

    def test_escaped_literal_continuations_remain_literals(self):
        source = (
            'const char* text = "\\\nauto ignored = 42;";\n'
            "char letter = '\\\nX';\n"
            'auto fn = [] { return 42; };\n'
        )
        (self.root / "quotes.cpp").write_text(source)
        result = self.audit()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_allowlist_regeneration_is_idempotent(self):
        (self.root / "value.cpp").write_text("auto value = 42;\n")
        self.assertEqual(self.audit("--write-allowlist").returncode, 0)
        first = (self.root / "tools/cpp_auto_allowlist.txt").read_text()
        self.assertIn("value.cpp|auto value = 42;", first)
        self.assertEqual(self.audit("--write-allowlist").returncode, 0)
        self.assertEqual((self.root / "tools/cpp_auto_allowlist.txt").read_text(), first)
        self.assertEqual(self.audit().returncode, 0)

    def test_empty_allowlist_snippets_are_rejected(self):
        (self.root / "value.cpp").write_text("auto value = 42;\n")
        allowlist = self.root / "tools/cpp_auto_allowlist.txt"
        allowlist.parent.mkdir()
        for rule in ["value.cpp|", "value.cpp|   "]:
            with self.subTest(rule=rule):
                allowlist.write_text(rule + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("empty snippet", result.stderr)

    def test_iterator_calls_inside_other_initializers_need_types(self):
        declarations = [
            "auto total = std::accumulate(values.begin(), values.end(), 0);",
            "auto count = std::distance(values.begin(), values.end());",
            "auto first = *values.begin();",
            "auto name = names.begin()->second;",
            "auto copy = std::vector<int>(values.begin(), values.end());",
            "auto found = std::find(values.begin(), values.end(), 3) != values.end();",
            "auto size = values.end() - values.begin();",
            "auto it = table.find(0)->second;",
            "auto it = std::next(values.begin()) == values.end();",
            "auto value = std::move(*values.begin());",
            "auto offset = std::find(values.begin(),\n    values.end(), 3) - values.begin();",
            "if (auto value = std::count(values.begin(), values.end(), 3); value) {}",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "iterator.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("iterator.cpp:1", result.stderr)

    def test_iterator_initializers_remain_allowed(self):
        declarations = [
            "auto it = values.begin();",
            "auto last = values.rbegin();",
            "auto it = table.find(key);",
            'auto it = table.find("key; (");',
            "auto it = std::find(values.begin(), values.end(), 3);",
            "auto it = std::max_element(values.begin(), values.end());",
            "auto it = std::find_if(values.begin(), values.end(), [](int n) { return n > 2; });",
            "auto it{values.begin()};",
            "auto next = std::next(it);",
            "auto previous = std::prev(values.end(), 2);",
            "auto it = (values.begin());",
            "auto it = markets[0].legs.begin();",
            "auto range = table.equal_range(key);",
            "for (auto it = values.begin(); it != values.end(); ++it) {}",
            "if (auto it = table.find(key); it != table.end()) {}",
            "auto it = std::find(values.begin(),\n    values.end(), 3);",
            "auto it = std::find(values.begin(), // first\n    values.end(), 3);",
            "auto it = ptr->begin();",
            "auto it = ptr->find(key);",
            "if (a == b) auto fn = [] { return 42; };",
            "auto fn = [ok = a == b] { return ok; };",
            "case 1: auto it = ptr->begin();",
            "default: auto fn = [] { return 42; };",
            "else auto it = values.end();",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "iterator.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_control_prefix_scalar_declarations_need_types(self):
        declarations = [
            "case 1: auto value = compute();",
            "default: auto value = 42;",
            "else auto value = compute();",
            "if (ready) auto value = compute();",
            "if constexpr (ready) auto value = compute();",
            "} else if (a == b) auto value = compute();",
            "auto value = ptr->find(key);",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "prefix.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("prefix.cpp:1", result.stderr)

    def test_decltype_auto_declarations_need_types(self):
        declarations = [
            "decltype(auto) value = compute();",
            "decltype( auto ) value = compute();",
            "static decltype(auto) value = compute();",
            "if (decltype(auto) value = compute(); value) {}",
            "decltype(auto) value = [] { return 42; }();",
            "decltype(auto) total = std::accumulate(values.begin(), values.end(), 0);",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "decltype.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("decltype.cpp:1", result.stderr)

    def test_decltype_auto_shares_the_auto_exceptions(self):
        declarations = [
            "decltype(auto) fn = [] { return 42; };",
            "decltype(auto) it = values.begin();",
            "decltype(auto) value = compute(); // auto-ok: forwards a reference",
        ]
        for declaration in declarations:
            with self.subTest(declaration=declaration):
                (self.root / "decltype.cpp").write_text(declaration + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_header_and_inline_sources_are_audited(self):
        suffixes = [".h", ".ipp", ".inl"]
        for suffix in suffixes:
            (self.root / f"value{suffix}").write_text("auto value = 42;\n")
        result = self.audit()
        self.assertEqual(result.returncode, 1, result.stdout)
        for suffix in suffixes:
            self.assertIn(f"value{suffix}:1", result.stderr)

    def test_format_and_audit_cover_the_same_sources(self):
        makefile = (SCRIPT.parents[1] / "Makefile").read_text()
        command = re.search(r"^CPP_SOURCES = git ls-files[^|]*", makefile, re.MULTILINE)
        self.assertIsNotNone(command)
        self.assertEqual(set(re.findall(r"'\*(\.\w+)'", command[0])), cpp_auto_audit.CPP_SUFFIXES)

    def test_scoped_case_labels_are_audited(self):
        disallowed = [
            "case Mode::Ready: auto value = compute();",
            "case ::Global::Ready: auto value = compute();",
            "case flag ? Mode::A : Mode::B: auto value = compute();",
        ]
        for line in disallowed:
            with self.subTest(line=line):
                (self.root / "switch.cpp").write_text(f"switch (m) {{\n{line}\n}}\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("switch.cpp:2", result.stderr)

        (self.root / "switch.cpp").write_text(
            "switch (m) {\ncase Mode::Ready: auto fn = []() {};\n}\n"
        )
        result = self.audit()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_auto_return_functions_and_direct_init_lambdas_are_allowed(self):
        sources = [
            "auto foo() -> int { return 1; }",
            "constexpr auto foo(int x) { return x + 1; }",
            "auto bar();",
            "auto fn{[] { return 42; }};",
            "auto fn([] { return 42; });",
            "auto it = [&]() { return values.at(0).begin(); }();",
        ]
        for source in sources:
            with self.subTest(source=source):
                (self.root / "modern.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_concept_constrained_auto_is_audited(self):
        disallowed = [
            "std::integral auto x = compute();",
            "MyConcept<int> auto y = compute();",
        ]
        for source in disallowed:
            with self.subTest(source=source):
                (self.root / "concept.cpp").write_text(source + "\n")
                result = self.audit()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("concept.cpp:1", result.stderr)


if __name__ == "__main__":
    unittest.main()
