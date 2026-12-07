#!/usr/bin/env python3
"""Black-box checks through the public CLI. Only the Python standard library is needed."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

PROJECT = Path(__file__).resolve().parents[1]
BINARY = PROJECT / "build" / "excheck"
COMMON = '#include <excheck/throws.hpp>\n'
CLASSES = "struct B {}; struct D : B {}; struct U {};\n"
FLAGS = ["-I" + str(PROJECT / "include"), *shlex.split(os.environ.get("EXCHECK_TEST_CLANG_FLAGS", ""))]


class CheckerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(dir=PROJECT / "build")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def run_cli(self, *args):
        return subprocess.run([BINARY, *args], cwd=self.root, text=True, capture_output=True, timeout=15)

    def compare_job_counts(self, expected_status, *args):
        serial = self.run_cli("-j", "1", *args)
        self.assertEqual(serial.returncode, expected_status, serial.stderr)
        for options in [("--jobs", "2"), ("-j4",)]:
            with self.subTest(options=options):
                parallel = self.run_cli(*options, *args)
                self.assertEqual(parallel.returncode, expected_status, parallel.stderr)
                self.assertEqual(parallel.stdout, serial.stdout)
                self.assertEqual(parallel.stderr, serial.stderr)
        return serial

    def check(self, body, code=0, contains=(), absent=()):
        (self.root / "unit.cpp").write_text(COMMON + body)
        run = self.run_cli("unit.cpp", "--", *FLAGS)
        self.assertEqual(run.returncode, code, run.stderr)
        for expected in contains:
            self.assertIn(expected, run.stderr)
        for excluded in absent:
            self.assertNotIn(excluded, run.stderr)
        return run.stderr

    def test_explicit_contract_even_for_empty_body(self):
        self.check("void f() {} void ok() noexcept {}", 1, ["[EX001] f needs"], ["ok needs"])

    def test_noexcept_false_is_incomplete(self):
        self.check("void f() noexcept(false) {}", 1, ["[EX001]"])

    def test_computed_nonthrowing(self):
        self.check("constexpr bool flag = true; void f() noexcept(flag) {}")

    def test_named_types_and_alias(self):
        self.check(CLASSES + "using Alias=B; EXC_THROWS(Alias, int) void f(bool b) { if(b) throw D{}; throw 1; }")

    def test_missing_type_has_real_location(self):
        out = self.check(CLASSES + "EXC_THROWS(B) void f() { throw U{}; }\n",
                         1, ["[EX002] f does not cover U", "note: throw U"])
        self.assertRegex(out, r"unit\.cpp:3:\d+: note: throw U")

    def test_no_user_or_arithmetic_conversions(self):
        self.check("struct F { operator int() const noexcept {return 1;} };\n"
                   "EXC_THROWS(int) void f() { throw F{}; }\n"
                   "EXC_THROWS(double) void g() { throw 1; }", 1,
                   ["f does not cover F", "g does not cover int"])

    def test_inaccessible_and_ambiguous_bases(self):
        self.check("struct B {}; struct L:B {}; struct R:B {}; struct Amb:L,R {}; "
                   "struct Priv:private B {}; struct Prot:protected B {};\n"
                   "EXC_THROWS(B) void f(int n) {if(n==1) throw Priv{}; if(n==2) throw Prot{}; throw Amb{};}",
                   1, ["does not cover Priv", "does not cover Prot", "does not cover Amb"])

    def test_public_virtual_diamond_via_one_public_path(self):
        self.check("struct B {}; struct L:public virtual B {}; struct R:private virtual B {}; struct D:L,R {};\n"
                   "EXC_THROWS(B) void f(D const& d) { throw d; }")

    def test_pointer_and_nullptr(self):
        self.check(CLASSES + "EXC_THROWS(const B*) void f(D* d, bool b) { if(b) throw d; throw nullptr; }\n"
                   "EXC_THROWS(void*) void g(int* p) { throw p; }")

    def test_deep_pointer_qualifications(self):
        self.check("EXC_THROWS(const int* const*) void yes(int** x) { throw x; }\n"
                   "EXC_THROWS(const int**) void no(int** x) { throw x; }", 1, ["no does not cover"], ["yes does not"])

    def test_no_qualifier_drop(self):
        self.check("EXC_THROWS(int*) void f(const int* p) {throw p;}", 1, ["does not cover const int *"])

    def test_function_and_member_pointer(self):
        self.check("struct S{int i;}; using F=void(*)(); using Safe=void(*)() noexcept;\n"
                   "EXC_THROWS(F) void f(Safe p) {throw p;} "
                   "EXC_THROWS(int S::*) void g() {throw nullptr;}")

    def test_mutable_pointer_reference_handler(self):
        self.check(CLASSES + "EXC_THROWS(U) void f(D* p) {try {throw p;} catch(B*&) {}}\n"
                   "void g(D* p) noexcept { try {throw p;} catch(B* const&) {} }",
                   1, ["f does not cover D *"], ["g can reach"])

    def test_catch_order_and_siblings(self):
        self.check(CLASSES + "EXC_THROWS(U) void f() { try {throw D{};} catch(D&) {throw U{};} "
                   "catch(B&) {throw 1;} catch(...) {throw 2;} }")

    def test_rethrow_preserves_derived_type(self):
        self.check(CLASSES + "EXC_THROWS(U) void f() {try {throw D{};} catch(B const&) {throw;}}",
                   1, ["does not cover D", "note: rethrow", "note: throw D"])

    def test_throw_caught_variable_slices(self):
        self.check(CLASSES + "EXC_THROWS(D) void f() {try {throw D{};} catch(B const& e) {throw e;}}",
                   1, ["does not cover B"], ["does not cover D"])

    def test_nonthrowing_boundary_is_local(self):
        self.check("void inner() noexcept {throw 1;} void outer() noexcept {inner();}",
                   1, ["inner can reach its noexcept boundary with int"], ["outer can reach"])

    def test_self_and_mutual_recursion(self):
        out = self.check(CLASSES + "EXC_THROWS(B) void z(bool);\n"
                         "EXC_THROWS(B) void a(bool b) { z(b); }\n"
                         "EXC_THROWS(B) void z(bool b) {if(b) a(false); else throw U{};}",
                         1, ["a does not cover U", "z does not cover U", "note: call to z"])
        self.assertLess(out.count("note:"), 6)

    def test_opaque_contract_and_partial_handlers(self):
        self.check(CLASSES + "EXC_THROWS(B) void api();\n"
                   "EXC_THROWS(B) void f() {try {api();} catch(D&) {throw U{};}}", 1,
                   ["f does not cover U", "note: throw U"])

    def test_visible_definition_does_not_weaken_public_contract(self):
        self.check(CLASSES + "EXC_THROWS(B) void api() {throw D{};}\n"
                   "EXC_THROWS(D) void client(){api();}", 1,
                   ["client does not cover B", "note: api declares B"], ["does not cover D"])

    def test_indirect_unknown_and_catchall(self):
        self.check(CLASSES + "EXC_THROWS(B) void f(void (*p)()) {p();}\n"
                   "void caught(void (*p)()) noexcept {try {p();} catch(...) {}}\n"
                   "void safe(void (*p)() noexcept) noexcept {p();}", 1,
                   ["[EX003] f:", "indirect"], ["[EX003] caught", "[EX003] safe"])

    def test_opaque_call_reports_unknown(self):
        self.check("void api(); void f() noexcept {api();}", 1, ["[EX003] f:", "api has no usable"])

    def test_unevaluated_discarded_and_lambda(self):
        self.check("int danger(); void f() noexcept {(void)noexcept(danger()); (void)sizeof(danger()); "
                   "if constexpr(false){danger();} auto fn=[]() EXC_THROWS(int) {throw 1;}; (void)fn;}", 1,
                   ["[EX001] danger"], ["[EX002]", "[EX003]"])

    def test_virtual_override_must_narrow(self):
        self.check(CLASSES + "struct X{EXC_THROWS(B) virtual void read()=0;};\n"
                   "struct Y:X {EXC_THROWS(D) void read() override;};\n"
                   "struct Z:X {EXC_THROWS(U) void read() override;};\n"
                   "EXC_THROWS(B) void f(X& x){x.read();}", 1, ["[EX005] Z::read", "overridden declaration X::read"],
                   ["[EX005] Y", "[EX003] f"])

    def test_dynamic_dispatch_uses_interface_even_with_body(self):
        self.check(CLASSES + "struct X{EXC_THROWS(B) virtual void run() {}}; "
                   "void f(X& x) noexcept {x.run();}", 1,
                   ["f can reach its noexcept boundary with B", "virtual call to X::run", "X::run declares B"])

    def test_default_argument_runs_at_call(self):
        self.check("EXC_THROWS(int) int bad() { throw 1; } void g(int = bad()) noexcept {}\n"
                   "void a() noexcept {g();} void b() noexcept {g(2);}", 1,
                   ["a can reach", "default argument of g", "note: throw int"], ["b can reach", "g can reach"])

    def test_explicit_destructor_and_raii(self):
        self.check("struct R { EXC_THROWS(int) ~R() noexcept(false){throw 1;} }; "
                   "void f() noexcept {R r;}", 1, ["f can reach", "call to R::~R", "note: throw int"])

    def test_implicit_nonthrowing_destructor_requires_spelling(self):
        self.check("struct R { ~R() {} };", 1, ["[EX001] R::~R"])

    def test_throw_list_on_implicitly_noexcept_destructor(self):
        self.check("struct R { EXC_THROWS(int) ~R() {} };", 1, ["[EX004]"])

    def test_declaration_conflict(self):
        self.check("EXC_THROWS(int) void f(); EXC_THROWS(double) void f() {}", 1, ["[EX004]", "conflicting"])

    def test_template_is_visible_limitation(self):
        self.check("template<class T> EXC_THROWS(T) void f(T t) {throw t;}", 1, ["[EX006]"])

    def test_instantiated_function_templates_have_actual_effects(self):
        self.check(CLASSES + "template<class T> EXC_THROWS(T) void raise(T t) {throw t;}\n"
                   "EXC_THROWS(B) void f() {raise(D{}); raise(1);}", 1,
                   ["f does not cover int", "call to raise", "note: throw int"], ["[EX006]", "does not cover D"])

    def test_instantiated_noexcept_body_is_checked(self):
        self.check("template<class T> void nope(T t) noexcept {throw t;}\n"
                   "void g() noexcept {nope(1);}", 1, ["noexcept boundary with int"], ["g can reach", "[EX006]"])

    def test_lambda_has_own_contract_and_call_trace(self):
        self.check("void f() noexcept {auto x=[]() EXC_THROWS(int) {throw 1;}; x();}", 1,
                   ["f can reach its noexcept boundary with int", "operator()", "note: throw int"], ["EX001", "EX003"])

    def test_unannotated_lambda_is_reported_at_lambda(self):
        self.check("void f() noexcept {auto x=[]() {}; (void)x;}", 1,
                   ["[EX001]", "operator() needs"], ["f needs", "[EX002]"])

    def test_new_is_unverified(self):
        self.check("int* f() noexcept {return new int;}", 1, ["[EX003]", "NewExpr"])

    def test_hidden_range_operations(self):
        self.check("struct R { EXC_THROWS(int) int* begin(); int* end() noexcept; }; "
                   "void f(R& r) noexcept {for(auto i:r) (void)i;}\n"
                   "void a(int (&r)[3]) noexcept {for(auto i:r) (void)i;}", 1,
                   ["[EX003] f:", "range-for"], ["[EX003] a:"])

    def test_aggregate_default_member_initializer(self):
        self.check("EXC_THROWS(int) int bad() {throw 1;} struct S {int x=bad();};\n"
                   "void f() noexcept {S s{};} void ok() noexcept {S s{1};}", 1,
                   ["f can reach", "default member initializer", "throw int"], ["ok can reach"])

    def test_constructor_function_try_implicitly_rethrows(self):
        self.check("struct S { S() noexcept try {throw 1;} catch(int) {} };", 1,
                   ["S::S can reach", "implicit rethrow", "note: throw int"])

    def test_standard_exception_family(self):
        self.check("#include <stdexcept>\nEXC_THROWS(std::exception) void f(std::runtime_error const& e){throw e;}")

    def write_external_header(self, declarations):
        include = self.root / "sdk" / "include"
        include.mkdir(parents=True)
        (include / "dependency.hpp").write_text("#pragma once\nnamespace dep {\n" + declarations + "\n}\n")
        return str(include)

    def test_external_system_header_is_opaque_even_inside_project_root(self):
        include = self.write_external_header(
            "inline int read() { return 7; }\n"
            "template<class T> void work(T) { throw 1; }\n"
            "inline void safe() noexcept(true) {}\n"
            "EXC_THROWS(int) inline void annotated() noexcept(false) {throw 1;}")
        (self.root / "unit.cpp").write_text(COMMON + "#include <dependency.hpp>\n"
            "void unguarded() noexcept {dep::read();}\n"
            "void typed() noexcept {try {dep::annotated();} catch(int) {}}\n"
            "void caught() noexcept {try {dep::work(2);} catch(...) {}}\n"
            "void safe() noexcept {dep::safe();}\n"
            "void rethrow() noexcept {try {dep::read();} catch(...) {throw;}}\n"
            "void translated() noexcept {try {dep::read();} catch(...) {throw true;}}\n")
        args = ["unit.cpp", "--", "-isystem", include, *FLAGS]
        run = self.run_cli(*args)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertEqual(run.stderr.count("[EX007]"), 3, run.stderr)
        for line in (3, 4, 7):
            self.assertRegex(run.stderr, rf"unit\.cpp:{line}:\d+: error: \[EX007\]")
        self.assertIn("translated can reach its noexcept boundary with bool", run.stderr)
        self.assertNotRegex(run.stderr, r"dependency\.hpp:\d+:\d+: error:")
        self.assertNotIn("[EX003]", run.stderr)
        explicit = self.run_cli("--external-mode", "noexcept-only", *args)
        self.assertEqual(explicit.returncode, 1, explicit.stderr)
        self.assertEqual(explicit.stderr, run.stderr)

    def test_real_stl_checks_only_the_call_boundary(self):
        out = self.check("#include <vector>\n"
                         "void read(std::vector<int>& v) noexcept {(void)v.at(0);}\n"
                         "void guarded(std::vector<int>& v) noexcept {try {(void)v.at(0);} catch(...) {}}\n"
                         "void safe(std::vector<int>& v) noexcept {(void)v.size();}", 1)
        errors = [line for line in out.splitlines() if ": error:" in line]
        self.assertEqual(len(errors), 1, out)
        self.assertRegex(errors[0], r"unit\.cpp:3:\d+: error: \[EX007\]")
        (self.root / "range.cpp").write_text("#include <vector>\n"
            "void walk(std::vector<int>& v) noexcept {for (int x : v) (void)x;}\n")
        for policy in [("--external-mode=ignore",), ("--suppress=EX007",)]:
            with self.subTest(policy=policy):
                run = self.run_cli(*policy, "range.cpp", "--", *FLAGS)
                self.assertEqual(run.returncode, 0, run.stderr)

    def test_external_constructors_and_scope_exit(self):
        include = self.write_external_header(
            "struct C {C(); ~C() noexcept;};\n"
            "struct D {D() noexcept; ~D() noexcept(false);};\n"
            "struct S {S() noexcept; ~S() noexcept;};")
        (self.root / "unit.cpp").write_text("#include <dependency.hpp>\n"
            "void constructor() noexcept {dep::C c;}\n"
            "void destructor() noexcept {dep::D d;}\n"
            "void safe() noexcept {dep::S s;}\n"
            "void guarded() noexcept {try {dep::D d;} catch(...) {}}\n")
        args = ["unit.cpp", "--", "-isystem", include, *FLAGS]
        run = self.run_cli(*args)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertEqual(run.stderr.count("[EX007]"), 2, run.stderr)
        for line in (2, 3):
            self.assertRegex(run.stderr, rf"unit\.cpp:{line}:\d+: error: \[EX007\]")
        ignored = self.run_cli("--external-mode", "ignore", *args)
        self.assertEqual(ignored.returncode, 0, ignored.stderr)

    def test_external_aggregates_follow_member_exception_specs(self):
        include = self.write_external_header(
            "struct Guard {Guard() noexcept; ~Guard() noexcept(false);}; struct Box {Guard member;};\n"
            "struct Calm {Calm() noexcept; ~Calm() noexcept;}; struct CalmBox {Calm member;};")
        (self.root / "unit.cpp").write_text("#include <dependency.hpp>\n"
            "void danger() noexcept {dep::Box box{};}\n"
            "void safe() noexcept {dep::CalmBox box{};}\n")
        args = ["unit.cpp", "--", "-isystem", include, *FLAGS]
        strict = self.run_cli(*args)
        self.assertEqual(strict.returncode, 1, strict.stderr)
        errors = [line for line in strict.stderr.splitlines() if ": error:" in line]
        self.assertEqual(len(errors), 1, strict.stderr)
        self.assertRegex(errors[0], r"unit\.cpp:2:\d+: error: \[EX007\]")
        for policy in [("--external-mode=ignore",), ("--suppress=EX007",)]:
            with self.subTest(policy=policy):
                run = self.run_cli(*policy, *args)
                self.assertEqual(run.returncode, 0, run.stderr)

    def test_standard_local_values_have_nothrow_cleanup(self):
        self.check("#include <vector>\n#include <string>\n"
                   "void safe() noexcept {std::string value; std::vector<int> data; "
                   "(void)value.empty(); (void)data.empty();}")

    def test_external_dir_excludes_sources_and_headers_but_not_sibling_prefix(self):
        include = self.write_external_header("int read();")
        (self.root / "sdk" / "library.cpp").write_text('#include "include/dependency.hpp"\nint dep::read(){throw 1;}\n')
        (self.root / "sdk_project").mkdir()
        (self.root / "sdk_project" / "mine.cpp").write_text("void mine() {}\n")
        (self.root / "client.cpp").write_text("#include <dependency.hpp>\nvoid f() noexcept {dep::read();}\n")
        run = self.compare_job_counts(1, "--external-dir", "sdk", "sdk/library.cpp",
                                      "sdk_project/mine.cpp", "client.cpp", "--", "-I", include, *FLAGS)
        self.assertRegex(run.stderr, r"client\.cpp:2:\d+: error: \[EX007\]")
        self.assertIn("[EX001] mine needs", run.stderr)
        self.assertNotRegex(run.stderr, r"(dependency\.hpp|library\.cpp):\d+:\d+: error:")
        self.assertNotIn("[EX002]", run.stderr)

    def test_external_compile_commands_are_skipped_before_parsing(self):
        include = self.write_external_header("void load();")
        (self.root / "app").mkdir()
        (self.root / "app" / "main.cpp").write_text("#include <dependency.hpp>\nvoid f() noexcept {dep::load();}\n")
        (self.root / "sdk" / "unused.cpp").write_text("#error standalone vendor source must not be parsed\n")
        commands = [dict(directory=str(self.root), file=f, arguments=["c++", "-I", include, *FLAGS, "-c", f])
                    for f in ["sdk/unused.cpp", "app/main.cpp"]]
        (self.root / "compile_commands.json").write_text(json.dumps(commands))
        for scope in [("--root", "app"), ("--external-dir", "sdk")]:
            with self.subTest(scope=scope):
                run = self.run_cli(*scope, "-p", ".")
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertRegex(run.stderr, r"main\.cpp:2:\d+: error: \[EX007\]")
                self.assertNotIn("standalone vendor source", run.stderr)

    def test_ignoring_external_effect_preserves_project_arguments_and_defaults(self):
        include = self.write_external_header("void take(int); void defaulted(int = ::arg()) noexcept;")
        (self.root / "unit.cpp").write_text(COMMON + "EXC_THROWS(int) int arg() {throw 1;}\n"
            "#include <dependency.hpp>\n"
            "void literal() noexcept {dep::take(0);}\n"
            "void explicit_arg() noexcept {dep::take(arg());}\n"
            "void default_arg() noexcept {dep::defaulted();}\n")
        run = self.run_cli("--external-mode", "ignore", "--external-dir", "sdk", "unit.cpp",
                           "--", "-I", include, *FLAGS)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertNotIn("[EX007]", run.stderr)
        self.assertNotIn("[EX003]", run.stderr)
        self.assertIn("explicit_arg can reach its noexcept boundary with int", run.stderr)
        self.assertIn("default_arg can reach its noexcept boundary with int", run.stderr)
        self.assertNotIn("literal can reach", run.stderr)

    def test_suppress_external_check_per_function_and_preserve_propagation(self):
        include = self.write_external_header("void read();")
        (self.root / "unit.cpp").write_text(COMMON + "#include <dependency.hpp>\n"
            "struct Work {\n"
            "  // excheck-suppress EX007\n"
            "  EXC_THROWS(int) void apply() {dep::read();}\n"
            "};\n"
            "EXC_THROWS(int) void wrapper(Work& w) {w.apply();}\n"
            'constexpr auto text = "// excheck-suppress EX007";\n'
            "void unsuppressed() noexcept {dep::read();}\n"
            "// excheck-suppress EX007\n"
            "void mixed(void (*p)()) noexcept {dep::read(); p(); throw 1;}\n")
        run = self.run_cli("--external-dir", "sdk", "unit.cpp", "--", "-I", include, *FLAGS)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertEqual(run.stderr.count("[EX007]"), 2, run.stderr)
        for line in (7, 9):
            self.assertRegex(run.stderr, rf"unit\.cpp:{line}:\d+: error: \[EX007\]")
        self.assertIn("[EX003] mixed:", run.stderr)
        self.assertIn("mixed can reach its noexcept boundary with int", run.stderr)

    def test_suppressed_declaration_across_units(self):
        include = self.write_external_header("void read();")
        (self.root / "api.hpp").write_text(COMMON + "// excheck-suppress EX007\nEXC_THROWS(int) void wrapped();\n")
        (self.root / "lib.cpp").write_text('#include "api.hpp"\n#include <dependency.hpp>\nvoid wrapped() {dep::read();}\n')
        (self.root / "client.cpp").write_text('#include "api.hpp"\nEXC_THROWS(int) void client() {wrapped();}\n')
        run = self.compare_job_counts(1, "--external-dir", "sdk", "client.cpp", "lib.cpp", "--", "-I", include, *FLAGS)
        self.assertEqual(run.stderr.count("[EX007]"), 1, run.stderr)
        self.assertRegex(run.stderr, r"client\.cpp:2:\d+: error: \[EX007\]")
        self.assertIn("wrapped", run.stderr)

    def test_global_suppression_is_specific_and_preserves_possible_handlers(self):
        include = self.write_external_header("void read();")
        (self.root / "unit.cpp").write_text("#include <dependency.hpp>\n"
            "void f(void (*p)()) noexcept {dep::read(); p();}\n"
            "void g() noexcept {try {dep::read();} catch(...) {throw 1;}}\n")
        for options in [("--suppress", "EX007"), ("--suppress=EX007",)]:
            with self.subTest(options=options):
                run = self.run_cli(*options, "unit.cpp", "--", "-isystem", include, *FLAGS)
                self.assertEqual(run.returncode, 1, run.stderr)
                self.assertNotIn("[EX007]", run.stderr)
                self.assertIn("[EX003] f:", run.stderr)
                self.assertIn("g can reach its noexcept boundary with int", run.stderr)
        (self.root / "unit.cpp").write_text("#include <dependency.hpp>\nvoid f() noexcept {dep::read();}\n")
        run = self.run_cli("--suppress=EX007", "unit.cpp", "--", "-isystem", include, *FLAGS)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_invalid_external_policy_flags(self):
        (self.root / "unit.cpp").write_text("void ok() noexcept {}\n")
        for options in [("--external-mode", "everything"), ("--suppress=EX999",), ("--external-dir",)]:
            with self.subTest(options=options):
                run = self.run_cli("unit.cpp", *options)
                self.assertEqual(run.returncode, 2, run.stderr)

    def test_bad_cpp_is_an_input_error(self):
        self.check("EXC_THROWS(Missing) void f();", 2, ["Missing"], ["[EX001]"])

    def test_multifile_database_and_header_inheritance(self):
        inc = self.root / "local"
        inc.mkdir()
        (inc / "api.hpp").write_text(COMMON + CLASSES + "EXC_THROWS(B) void source();\n")
        (self.root / "source.cpp").write_text('#include "api.hpp"\nvoid source(){throw U{};}\n')
        (self.root / "client.cpp").write_text('#include "api.hpp"\nEXC_THROWS(B) void client(){source();}\n')
        build = self.root / "out"
        build.mkdir()
        entries = [dict(directory=str(self.root), file=f, arguments=["c++", "-std=c++20", "-Ilocal", *FLAGS,
                                                                     "-c", f, "-o", "ignored.o"])
                   for f in ["client.cpp", "source.cpp"]]
        (build / "compile_commands.json").write_text(json.dumps(entries))
        run = self.compare_job_counts(1, "-p", "out")
        self.assertIn("client does not cover U", run.stderr)
        self.assertRegex(run.stderr, r"client\.cpp:2:\d+: note: call to source")
        self.assertRegex(run.stderr, r"source\.cpp:2:\d+: note: throw U")
        self.assertNotIn("EX001", run.stderr)
        self.assertFalse((self.root / "ignored.o").exists())

    def test_internal_functions_in_files_with_same_basename(self):
        for folder, typ, val in [("left", "int", "1"), ("right", "double", "1.0")]:
            (self.root / folder).mkdir()
            (self.root / folder / "part.cpp").write_text(
                COMMON + f"EXC_THROWS({typ}) static void impl() {{throw {val};}}\n"
                + f"EXC_THROWS({typ}) void {folder}() {{impl();}}\n")
        self.compare_job_counts(0, "left/part.cpp", "right/part.cpp", "--", *FLAGS)

    def test_base_relations_from_a_separate_unit(self):
        (self.root / "types.cpp").write_text("struct B {}; struct D : B {}; struct P : private B {};\n")
        (self.root / "client.cpp").write_text(COMMON + "struct B; struct D; struct P;\n"
            "EXC_THROWS(D) void object_api(); EXC_THROWS(D*) void ptr_api(); EXC_THROWS(P) void private_api();\n"
            "EXC_THROWS(B) void object_ok() {object_api();}\n"
            "EXC_THROWS(const B*) void ptr_ok() {ptr_api();}\n"
            "EXC_THROWS(B) void bad() {private_api();}\n")
        run = self.compare_job_counts(1, "client.cpp", "types.cpp", "--", *FLAGS)
        self.assertIn("bad does not cover P", run.stderr)
        self.assertNotIn("object_ok does not cover", run.stderr)
        self.assertNotIn("ptr_ok does not cover", run.stderr)

    def test_build_variants_keep_distinct_effects_from_one_header(self):
        # Two targets compile the same input under different preprocessor flags.
        # The throw location and function identity are identical in both.
        (self.root / "common.hpp").write_text(COMMON + "EXC_THROWS(int) inline void step() { throw BAD{}; }\n")
        (self.root / "unit.cpp").write_text('#include "common.hpp"\nEXC_THROWS(int) void run() {step();}\n')
        commands = [dict(directory=str(self.root), file="unit.cpp",
                         arguments=["c++", *FLAGS, "-DBAD=" + typ, "-c", "unit.cpp", "-o", typ + ".o"])
                    for typ in ("bool", "double")]
        (self.root / "compile_commands.json").write_text(json.dumps(commands))
        run = self.compare_job_counts(1, "-p", ".")
        for typ in ["bool", "double"]:
            self.assertIn("run does not cover " + typ, run.stderr)
            self.assertIn("step does not cover " + typ, run.stderr)
            self.assertIn("note: throw " + typ, run.stderr)

    def test_parallel_compile_commands_keep_their_working_directories(self):
        commands = []
        for folder, typ in [("left", "int"), ("right", "double")]:
            directory = self.root / folder
            include = directory / "headers"
            include.mkdir(parents=True)
            (include / "config.hpp").write_text(f"using Error = {typ};\n")
            source = self.root / (folder + ".cpp")
            source.write_text(COMMON + '#include <config.hpp>\n' +
                              f"EXC_THROWS({typ}) void {folder}() {{throw Error{{}};}}\n")
            commands.append(dict(directory=str(directory), file=str(source),
                                 arguments=["c++", "-Iheaders", *FLAGS, "-c", str(source)]))
        (self.root / "compile_commands.json").write_text(json.dumps(commands))
        self.compare_job_counts(0, "-p", ".")

    def test_failed_units_prevent_partial_analysis(self):
        (self.root / "first.cpp").write_text("void unannotated() {}\n")
        (self.root / "second.cpp").write_text("MissingType1 x;\n")
        (self.root / "third.cpp").write_text("MissingType2 y;\n")
        run = self.compare_job_counts(2, "first.cpp", "second.cpp", "third.cpp", "--", *FLAGS)
        self.assertIn("MissingType1", run.stderr)
        self.assertIn("MissingType2", run.stderr)
        self.assertNotIn("[EX001]", run.stderr)

    def test_job_count_must_be_a_positive_integer(self):
        (self.root / "unit.cpp").write_text("void f() noexcept {}\n")
        for options in [("-j0",), ("-j", "-1"), ("--jobs", "2x"), ("--jobs",)]:
            with self.subTest(options=options):
                run = self.run_cli("unit.cpp", *options)
                self.assertEqual(run.returncode, 2, run.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
