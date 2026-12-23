#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/option.hh>

#include "codegen/llvm_scope.hh"
#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/translate_c.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

struct extra_file {
    std::string_view path;
    std::string_view source;
};

struct outcome {
    stdx::option<clap::error> error;
    std::string               printed;
    // The ghoti source written to standard output
    std::string written{};
};

// Reads `header`, written beside `others`, with this machine's own C library left out
[[nodiscard]] auto read_header(std::string_view               header,
                               cmd::translate::options        opts   = {},
                               const std::vector<extra_file>& others = {}) -> outcome {
    const tempdir dir{"translate_c"};
    dir.write("api.h", header);
    for (const auto& other : others) { dir.write(other.path, other.source); }
    opts.header             = dir.path / "api.h";
    opts.no_system_includes = true;
    for (auto& include_dir : opts.include_dirs) { include_dir = (dir.path / include_dir).string(); }

    std::ostringstream   printed;
    std::ostringstream   written;
    cmd::translate_c_cmd cmd{std::move(opts), printed, written};
    const auto           done{cmd.execute()};
    return {
        done ? stdx::none : stdx::option<clap::error>{done.error()}, printed.str(), written.str()};
}

// The ghoti source `header` translates to
[[nodiscard]] auto translated(std::string_view header, cmd::translate::options opts = {})
    -> std::string {
    const auto read{read_header(header, std::move(opts))};
    INFO(read.printed);
    REQUIRE_FALSE(read.error);
    return read.written;
}

// `source` with each run of whitespace as one space, so a check reads past where lines break
[[nodiscard]] auto flattened(std::string_view source) -> std::string {
    std::string out;
    for (const char c : source) {
        const bool space{c == ' ' || c == '\n' || c == '\r' || c == '\t'};
        if (space && (out.empty() || out.back() == ' ')) { continue; }
        out += space ? ' ' : c;
    }
    return out;
}

// Whether `source` is a ghoti module the compiler accepts, for `target` when one is given
[[nodiscard]] auto analyzes(std::string_view source, std::string_view target = {}) -> bool {
    const codegen::llvm_scope scope;
    const tempdir             dir{"translate_c_analyze"};
    dir.write("api.gh", source);
    cmd::build::options opts{.input_path = dir.path / "api.gh"};
    if (!target.empty()) { opts.target_opts.triple_str.emplace(target); }
    cmd::analyze_cmd cmd{std::move(opts), false};
    return cmd.execute().has_value();
}

} // namespace

TEST_CASE("translate-c reads a header that is valid C") {
    const auto read{read_header(R"(
struct point { int x, y; };
typedef unsigned long long big;
int distance(const struct point *a, const struct point *b);
)")};
    CHECK_FALSE(read.error);
    CHECK(read.printed.empty());
    CHECK(read.written.starts_with("// Translated from api.h by ghoti "));
}

TEST_CASE("translate-c finds the headers the compiler ships") {
    const auto read{read_header(R"(
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
size_t count(const uint8_t *bytes, bool all, va_list more);
)")};
    INFO(read.printed);
    CHECK_FALSE(read.error);
}

TEST_CASE("translate-c reports what clang says about a header, where it says it") {
    const auto read{read_header("struct point { int x; y; };\nint f(void)\n")};
    CHECK(UNWRAP(read.error) == clap::error::TRANSLATION_FAILED);
    CHECK(read.printed.contains("error[C_HEADER]: type name requires a specifier or qualifier"));
    CHECK(read.printed.contains("api.h:1:23"));
    CHECK(read.printed.contains(" 1 | struct point { int x; y; };"));
    CHECK(read.printed.contains("api.h:2:12"));
    CHECK(read.printed.contains("could not be read as C"));
    // Clang's own count of them is left out
    CHECK_FALSE(read.printed.contains("errors generated"));
}

TEST_CASE("translate-c takes include directories, macros and forced includes") {
    const std::string_view        header{R"(
#include "shape.h"
#ifndef WITH_AREA
#error "WITH_AREA is not defined"
#endif
#if LEVEL != 3
#error "LEVEL is not 3"
#endif
#ifdef DROPPED
#error "DROPPED is still defined"
#endif
shape first(before_t tag);
)"};
    const std::vector<extra_file> others{
        {.path = "inc/shape.h", .source = "typedef struct shape shape;\n"},
        {.path = "before.h", .source = "typedef int before_t;\n"},
    };

    SECTION("All given") {
        const tempdir dir{"translate_c_before"};
        dir.write("before.h", others[1].source);
        const auto read{read_header(header,
                                    {.include_dirs    = {"inc"},
                                     .defines         = {"WITH_AREA", "LEVEL=3", "DROPPED"},
                                     .undefines       = {"DROPPED"},
                                     .forced_includes = {(dir.path / "before.h").string()}},
                                    others)};
        INFO(read.printed);
        CHECK_FALSE(read.error);
    }

    SECTION("None given") {
        const auto read{read_header(header, {}, others)};
        CHECK(UNWRAP(read.error) == clap::error::TRANSLATION_FAILED);
        CHECK(read.printed.contains("'shape.h' file not found"));
    }
}

TEST_CASE("translate-c hands clang the arguments after '--'") {
    const auto read{
        read_header("int f(void) { return undeclared; }\n", {.clang_args = {"-Dundeclared=1"}})};
    INFO(read.printed);
    CHECK_FALSE(read.error);
}

TEST_CASE("translate-c refuses a header that isn't there, and a target it can't read for") {
    std::ostringstream   printed;
    cmd::translate_c_cmd missing{{.header = "no_such_header_3f9a.h"}, printed};
    CHECK(UNWRAP_ERR(missing.execute()) == clap::error::FILE_NOT_FOUND);

    const auto read{read_header("int f(void);\n", {.target = std::string{"not-a-target"}})};
    CHECK(UNWRAP(read.error) == clap::error::INVALID_TARGET);
}

TEST_CASE("translate-c spells C's scalars and pointers as ghoti's") {
    const auto source{translated(R"(
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void scalars(char a, signed char b, unsigned char c, short d, unsigned e, long f,
             unsigned long long g, float h, double i, long double j, bool k);
void sized(int8_t a, uint16_t b, int32_t c, uint64_t d, size_t e, ptrdiff_t f, uintptr_t g);
int *pointers(const char *a, void *b, const void *c, int **d, const volatile uint8_t *e,
              char *restrict f, int g[4], const char *h[]);
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("a: c_char, b: i8, c: u8, d: c_short, e: c_uint, f: c_long"));
    CHECK(flat.contains("g: c_ulonglong, h: f32, i: f64, j: c_longdouble, k: bool"));
    CHECK(flat.contains("a: i8, b: u16, c: i32, d: u64, e: usize, f: isize, g: usize"));
    CHECK(flat.contains("a: ^c_char, b: ^mut opaque, c: ^opaque, d: ^mut ^mut c_int"));
    CHECK(flat.contains("e: ^volatile u8, f: ^mut c_char, g: ^mut c_int, h: ^mut ^c_char"));
    CHECK(flat.contains("): ^mut c_int;"));
    // A fixed-width typedef is the ghoti type itself, so it is declared nowhere
    CHECK_FALSE(flat.contains("pub const int32_t"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c declares functions and globals 'extern'") {
    const auto source{translated(R"(
#include <stdarg.h>
int log_line(const char *fmt, ...);
int log_list(const char *fmt, va_list args);
_Noreturn void die(int type);
void each(void (*visit)(int item, void *user), int (*)(void));
int unnamed(int, const char *);
extern int verbose;
extern const double origin[2];
static int hidden(void) { return 0; }
static int counter;
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub extern const log_line: extern fn(fmt: ^c_char, ...): c_int;"));
    CHECK(flat.contains("pub extern const log_list: extern fn(fmt: ^c_char, args: c_va_list)"));
    // A keyword C uses as a name is quoted
    CHECK(flat.contains("pub extern const die: extern fn(@\"type\": c_int): noreturn;"));
    // A function is reached through a pointer C may leave null
    CHECK(
        source.contains("visit: builtin.Option(extern fn(arg0: c_int, arg1: ^mut opaque): void)"));
    CHECK(flat.contains("arg1: builtin.Option(extern fn(): c_int)"));
    CHECK(
        source.contains("pub extern const unnamed: extern fn(arg0: c_int, arg1: ^c_char): c_int;"));
    CHECK(flat.contains("pub extern let mut verbose: c_int;"));
    CHECK(flat.contains("pub extern let origin: [2]f64;"));
    CHECK(flat.contains("// - hidden: it is a 'static' function"));
    CHECK(flat.contains("// - counter: it is a 'static' variable"));
    CHECK_FALSE(flat.contains("const hidden"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c writes a 'va_list' parameter as 'c_va_list' on every target") {
    // x86-64 SysV's `va_list` is an array, which a parameter decays to a pointer
    const std::string target{
        GENERATE("x86_64-linux-gnu", "aarch64-linux-gnu", "x86_64-windows-msvc", "aarch64-macos")};
    CAPTURE(target);
    const auto source{translated(R"(
#include <stdarg.h>
int log_list(const char *fmt, va_list args);
void each(void (*visit)(va_list args));
)",
                                 {.target = target})};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub extern const log_list: extern fn(fmt: ^c_char, args: c_va_list)"));
    CHECK(flat.contains("visit: builtin.Option(extern fn(arg0: c_va_list): void)"));
    CHECK_FALSE(flat.contains("__va_list_tag"));
    CHECK(analyzes(source, target));
}

TEST_CASE("translate-c declares records, with C's tags and typedefs as one name each") {
    const auto source{translated(R"(
struct point { int x, y; };
typedef struct point point;
typedef struct { double re, im; } pair;
typedef struct node node_t;
struct node { struct node *next; point at; char name[16]; int tail[]; };
union number { long long i; double f; };
typedef struct handle handle;
struct outer { int kind; union { int i; float f; }; struct { short lo, hi; } range; };

// A tag and a function of one name, as C's `stat` is
struct stat { long size; };
int stat(const char *path, struct stat *out);
point midpoint(const node_t *a, union number n, handle *h, pair p, struct outer o);
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const point = extern struct { pub x: c_int, pub y: c_int, };"));
    CHECK(flat.contains("pub const pair = extern struct {"));
    CHECK(flat.contains("pub const node = extern struct {"));
    CHECK(flat.contains(" pub next: ^mut node, pub at: point, pub name: [16]c_char,"));
    CHECK(flat.contains(" pub tail: [0]c_int,"));
    CHECK(flat.contains("pub const node_t = node;"));
    CHECK(flat.contains("pub const number = extern union {"));
    // A type C never defines is one nothing can be known of
    CHECK(flat.contains("pub const handle = opaque {};"));
    CHECK(flat.contains("@[flatten] pub anon0: extern union {"));
    CHECK(flat.contains("pub range: extern struct {"));
    CHECK(flat.contains("pub const struct_stat = extern struct {"));
    CHECK(
        source.contains("pub extern const stat: extern fn(path: ^c_char, out: ^mut struct_stat)"));
    CHECK(flat.contains("a: ^node_t, n: number, h: ^mut handle, p: pair, o: outer"));
    // A typedef of a tag by its own name is the tag
    CHECK_FALSE(flat.contains("pub const point = point;"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c declares enums that hold values C didn't name") {
    const auto source{translated(R"(
enum color { RED, GREEN = 4, BLUE };
typedef enum { W_OK, W_FAIL = -1, W_SAME = 0 } status;
enum { BUF_SMALL = 64, BUF_BIG = 4096 };
enum wide { HUGE_ONE = 0x100000000 };
enum color pick(status s, enum wide w);
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const color = enum : c_uint { RED = 0, GREEN = 4, BLUE = 5, _, };"));
    // C puts an enumerator in the scope around its enum
    CHECK(flat.contains("pub const GREEN = color.GREEN;"));
    CHECK(flat.contains("pub const status = enum : c_int { W_OK = 0, W_FAIL = -1, _, };"));
    // Two enumerators of one value are one variant under two names
    CHECK(flat.contains("pub const W_SAME = status.W_OK;"));
    CHECK(flat.contains("pub const BUF_SMALL: c_int = 64;"));
    CHECK(flat.contains("HUGE_ONE = 4294967296,"));
    CHECK(flat.contains("pub extern const pick: extern fn(s: status, w: wide): color;"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c leaves opaque, and says so, what ghoti has no layout for") {
    const auto source{translated(R"(
struct __attribute__((packed)) straddling { unsigned a : 20; unsigned b : 20; unsigned c : 30; };
union __attribute__((aligned(16))) wide_union { int i; char c; };
_Complex double spin(void);
void use(struct straddling *s, union wide_union *u);
)",
                                 {.target = std::string{"x86_64-linux-gnu"}})};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const straddling = opaque {};"));
    CHECK(flat.contains("pub const wide_union = opaque {};"));
    CHECK(
        flat.contains("// - straddling: it is left opaque: its bitfields don't sit in an integer"));
    CHECK(flat.contains(
        "// - wide_union: it is left opaque: it is aligned past what its fields need"));
    CHECK(flat.contains("// - spin: its type '_Complex double' is one ghoti has no type for"));
    CHECK(flat.contains("extern fn(s: ^mut straddling, u: ^mut wide_union): void;"));
    CHECK(analyzes(source, "x86_64-linux-gnu"));
}

TEST_CASE("translate-c quotes the names ghoti reserves, wherever they are written") {
    const auto source{translated(R"(
typedef int type;
struct fn { type mut; };
struct holder { struct fn fn; struct { type let; } inner; };
type match(struct fn *comptime, void (*cb)(type));
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const @\"type\" = c_int;"));
    CHECK(flat.contains("pub const @\"fn\" = extern struct { pub @\"mut\": @\"type\", };"));
    // A field named as its type is would hide the type, which goes by an alias there
    CHECK(flat.contains("pub @\"fn\": fn_type,"));
    CHECK(flat.contains("pub const fn_type = @\"fn\";"));
    CHECK(flat.contains("pub inner: extern struct { pub @\"let\": @\"type\", },"));
    CHECK(flat.contains("pub extern const @\"match\": extern fn("));
    CHECK(flat.contains("@\"comptime\": ^mut @\"fn\""));
    CHECK(flat.contains("builtin.Option(extern fn(arg0: @\"type\"): void)"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c keeps the declarations '--allow' names, and what their types need") {
    constexpr std::string_view header{R"(
typedef int code;
struct inner { code value; };
struct row { int id; struct inner in; };
typedef struct db db;
struct unused { int x; };
int db_open(const char *path, db **out);
int db_read(db *d, struct row *out);
int db_hook(int kind);
int other(struct unused u);
static int db_hidden(void) { return 0; }
static int far_hidden(void) { return 0; }
)"};

    SECTION("Allowed by pattern, less the blocked") {
        const auto source{translated(header, {.allow = {"db_*"}, .block = {"db_h?ok"}})};
        INFO(source);
        const auto flat{flattened(source)};
        CHECK(flat.contains("pub extern const db_open:"));
        CHECK(flat.contains("pub extern const db_read:"));
        // A kept declaration keeps each type it names, and those the types they name
        CHECK(flat.contains("pub const db = opaque {};"));
        CHECK(flat.contains("pub const row = extern struct"));
        CHECK(flat.contains("pub const inner = extern struct"));
        CHECK(flat.contains("pub const code = c_int;"));
        CHECK_FALSE(flat.contains("db_hook"));
        CHECK_FALSE(flat.contains("other"));
        CHECK_FALSE(flat.contains("unused"));
        // What wasn't translated is filtered by the same names
        CHECK(flat.contains("// - db_hidden:"));
        CHECK_FALSE(flat.contains("far_hidden"));
        CHECK(analyzes(source));
    }

    SECTION("Blocked alone") {
        const auto flat{flattened(translated(header, {.block = {"other", "db_*"}}))};
        CHECK_FALSE(flat.contains("pub extern const"));
        CHECK(flat.contains("pub const unused = extern struct"));
    }
}

TEST_CASE("translate-c names the library and the linker's name of what it declares") {
    constexpr std::string_view header{R"(
int plain(void);
int renamed(void) __asm__("renamed_v2");
extern int flag __asm__("flag$v2");
)"};

    SECTION("With a library, where the declaration says both names") {
        const auto source{translated(header, {.library = "sqlite3"})};
        INFO(source);
        const auto flat{flattened(source)};
        CHECK(flat.contains("pub extern(\"sqlite3\") const plain: extern fn(): c_int;"));
        CHECK(flat.contains("pub extern(\"sqlite3\", \"renamed_v2\") const renamed:"));
        CHECK(flat.contains("pub extern(\"sqlite3\", \"flag$v2\") let mut flag: c_int;"));
        CHECK(analyzes(source));
    }

    SECTION("Without one, under the linker's name") {
        const auto source{translated(header)};
        INFO(source);
        const auto flat{flattened(source)};
        CHECK(flat.contains("pub extern const renamed_v2: extern fn(): c_int;"));
        CHECK(flat.contains("pub const renamed = renamed_v2;"));
        CHECK(flat.contains("pub extern let mut @\"flag$v2\": c_int;"));
        CHECK(analyzes(source));
    }
}

TEST_CASE("translate-c carries a calling convention other than C's") {
    const auto flat{flattened(translated(R"(
int __attribute__((stdcall)) hook(int code);
typedef void (__attribute__((fastcall)) *fast_cb)(int);
int __attribute__((vectorcall)) wide(float x);
)",
                                         {.target = std::string{"i686-windows-gnu"}}))};
    INFO(flat);
    CHECK(flat.contains("const hook: extern fn(code: c_int) callconv(.stdcall): c_int;"));
    CHECK(flat.contains("extern fn(arg0: c_int) callconv(.fastcall): void"));
    CHECK(
        flat.contains("// - wide: its calling convention 'vectorcall' is one ghoti has none for"));
}

TEST_CASE("translate-c reads '_Nonnull' as a reference") {
    constexpr std::string_view header{R"(
typedef struct stmt stmt;
int step(stmt *_Nonnull s, const int *_Nonnull out, void (*_Nonnull done)(int), stmt *maybe,
         volatile int *_Nonnull reg, int *_Nullable none);
)"};

    SECTION("By default") {
        const auto source{translated(header)};
        INFO(source);
        const auto flat{flattened(source)};
        CHECK(flat.contains("s: &mut stmt, out: &c_int, done: extern fn(arg0: c_int): void,"));
        CHECK(flat.contains("maybe: ^mut stmt,"));
        // A reference can't be volatile, so that one stays a pointer
        CHECK(flat.contains("reg: ^mut volatile c_int, none: ^mut c_int"));
        CHECK(analyzes(source));
    }

    SECTION("Turned off") {
        const auto flat{flattened(translated(header, {.no_nullability = true}))};
        CHECK(flat.contains("s: ^mut stmt, out: ^c_int, done: builtin.Option(extern fn("));
    }
}

TEST_CASE("translate-c declares the constants a header's macros fold to") {
    const auto source{translated(R"(
#include <stddef.h>
#define VERSION 3
#define NAME "widget \"one\"\n"
#define MAX ((size_t)1 << 20)
#define MASK 0xFFu
#define BIG 0x100000000LL
#define NEG (-5)
#define SUM (VERSION + 2)
#define RATIO 1.5
#define HALF 0.5f
#define LETTER 'a'
#define NOTHING ((void *)0)
#define IS_ON 1 == 1
)")};
    INFO(source);
    const auto flat{flattened(source)};
    // An `int` is the literal it was, which takes its type from where it is used
    CHECK(flat.contains("pub const VERSION = 3;"));
    CHECK(flat.contains("pub const NEG = -5;"));
    CHECK(flat.contains("pub const SUM = 5;"));
    CHECK(flat.contains("pub const LETTER = 97;"));
    CHECK(flat.contains("pub const IS_ON = 1;"));
    // Any other type is written, by the name the header gave it
    CHECK(flat.contains("pub const MAX: usize = 1048576;"));
    CHECK(flat.contains("pub const MASK: c_uint = 255;"));
    CHECK(flat.contains("pub const BIG: c_longlong = 4294967296;"));
    CHECK(flat.contains("pub const RATIO = 1.5;"));
    CHECK(flat.contains("pub const HALF: f32 = 0.5;"));
    CHECK(flat.contains(R"(pub const NAME = "widget \"one\"\n";)"));
    CHECK(flat.contains("pub const NOTHING = nullptr;"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c declares a macro that names a type or another declaration as that") {
    const auto source{translated(R"(
enum order { FIRST, SECOND };
int real_fn(void);
struct SELF { int x; };
#define HANDLE void *
#define uint unsigned int
#define ROW struct SELF
#define ALIAS_FN real_fn
#define ALIAS_E SECOND
#define SELF SELF
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const HANDLE = ^mut opaque;"));
    CHECK(flat.contains("pub const uint = c_uint;"));
    CHECK(flat.contains("pub const ROW = SELF;"));
    CHECK(flat.contains("pub const ALIAS_FN = real_fn;"));
    CHECK(flat.contains("pub const ALIAS_E = SECOND;"));
    // A macro that only names itself leaves the declaration as it is
    CHECK_FALSE(flat.contains("// - SELF"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c says which macros it could not make constants of") {
    const auto source{translated(R"(
extern int counter;
#define TWICE(x) ((x) * 2)
#define STMT do { } while (0)
#define RUNTIME (counter + 1)
#define ATTR __attribute__((unused))
#define counter counter_v2
#define EMPTY
#define GONE 1
#undef GONE
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("// - TWICE: it is a function-like macro"));
    CHECK(flat.contains("// - STMT: its expansion is not a constant or a type"));
    CHECK(flat.contains("// - RUNTIME: its expansion is not a constant"));
    CHECK(flat.contains("// - ATTR: its expansion is not a constant or a type"));
    CHECK(flat.contains("// - counter: a declaration already has its name"));
    // One that expands to nothing, or is undefined again, says nothing
    CHECK_FALSE(flat.contains("EMPTY"));
    CHECK_FALSE(flat.contains("GONE"));
    CHECK_FALSE(flat.contains("pub const TWICE"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c leaves a system header's untranslated macros unlisted") {
    const tempdir system{"translate_c_system"};
    system.write("sys.h", "#define SYS_LIMIT 64\n#define SYS_CALL(x) (x)\n#define SYS_RUN (f())\n");
    const auto flat{flattened(translated("#include <sys.h>\n#define OWN_CALL(x) (x)\n",
                                         {.system_include_dirs = {system.path.string()}}))};
    INFO(flat);
    CHECK(flat.contains("pub const SYS_LIMIT = 64;"));
    CHECK(flat.contains("// - OWN_CALL: it is a function-like macro"));
    CHECK_FALSE(flat.contains("SYS_CALL"));
    CHECK_FALSE(flat.contains("SYS_RUN"));
    // They are counted, there being too many in a real one to name
    CHECK(flat.contains("// - 2 more that system headers declare"));
}

TEST_CASE("translate-c declares a linker name once, however many C names share it") {
    const auto source{translated(R"(
int fprintf_like(const char *fmt, ...);
int ms_fprintf(const char *fmt, ...) __asm__("fprintf_like");
int first(void) __asm__("shared");
int second(void) __asm__("shared");
)")};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub extern const fprintf_like: extern fn(fmt: ^c_char, ...): c_int;"));
    CHECK(flat.contains("pub const ms_fprintf = fprintf_like;"));
    CHECK(flat.contains("pub extern const shared: extern fn(): c_int;"));
    CHECK(flat.contains("pub const first = shared;"));
    CHECK(flat.contains("pub const second = shared;"));
    CHECK(analyzes(source));
}

TEST_CASE("translate-c carries C's comments over as doc comments") {
    constexpr std::string_view header{R"(
/** A rectangle.
 *
 * Measured in pixels. */
struct rect {
    int x; /**< Left edge. */
    /* Top edge. */
    int y;
};

// How a widget is drawn
typedef enum {
    SOLID, /* Filled in */
    OUTLINE,
} style;

/// A pair, named by its typedef.
typedef struct { double re, im; } pair;

/* Opens a widget.
   Returns null when it can't. */
void *widget_open(const struct rect *bounds, style how);
)"};

    SECTION("By default") {
        const auto source{translated(header)};
        INFO(source);
        CHECK(source.contains("/// A rectangle.\n///\n/// Measured in pixels.\npub const rect ="));
        CHECK(source.contains(
            "    /// Left edge.\n    pub x: c_int,\n    /// Top edge.\n    pub y: c_int,"));
        CHECK(source.contains("/// How a widget is drawn\npub const style ="));
        CHECK(source.contains("    /// Filled in\n    SOLID = 0,"));
        CHECK(source.contains("/// A pair, named by its typedef.\npub const pair ="));
        CHECK(source.contains("/// Opens a widget.\n/// Returns null when it can't.\npub extern"));
        CHECK(analyzes(source));
    }

    SECTION("Left out") {
        const auto source{translated(header, {.no_doc_comments = true})};
        CHECK_FALSE(source.contains("///"));
    }
}

TEST_CASE("translate-c asserts that each record is laid out as C lays it out") {
    constexpr std::string_view header{R"(
struct mixed { char tag; double value; short count; };
union number { long long i; char bytes[3]; };
struct outer { char kind; union { int i; float f; }; struct mixed m; };
typedef struct hidden hidden;
struct bits { unsigned a : 3; };
)"};

    SECTION("By default") {
        const auto source{translated(header)};
        INFO(source);
        const auto flat{flattened(source)};
        CHECK(flat.contains("@assert(@sizeOf(mixed) == 24 and @alignOf(mixed) == 8);"));
        CHECK(flat.contains("@assert(@offsetOf(mixed, \"value\") == 8);"));
        CHECK(flat.contains("@assert(@offsetOf(mixed, \"count\") == 16);"));
        CHECK(flat.contains("@assert(@sizeOf(number) == 8 and @alignOf(number) == 8);"));
        CHECK(flat.contains("@assert(@offsetOf(number, \"bytes\") == 0);"));
        CHECK(flat.contains("@assert(@offsetOf(outer, \"anon0\") == 4);"));
        CHECK(flat.contains("@assert(@offsetOf(outer, \"m\") == 8);"));
        // A record with no layout of its own has none to assert
        CHECK_FALSE(flat.contains("@sizeOf(hidden)"));
        // The compiler agrees with every one of them
        CHECK(analyzes(source));
    }

    SECTION("Left out") {
        CHECK_FALSE(translated(header, {.no_layout_checks = true}).contains("@assert"));
    }

    SECTION("A layout that isn't C's doesn't compile") {
        auto                   source{translated(header)};
        const std::string_view field{"pub value: f64,"};
        source.replace(source.find(field), field.size(), "pub value: f32,");
        CHECK_FALSE(analyzes(source));
    }
}

TEST_CASE("translate-c says what it left out, and '--strict' refuses to leave anything") {
    constexpr std::string_view header{"static int hidden(void) { return 0; }\nint shown(void);\n"};

    SECTION("Listed where the output ends, by file name alone") {
        const auto read{read_header(header)};
        CHECK_FALSE(read.error);
        CHECK(read.printed.contains("Not translated: 1 of what the header declares"));
        CHECK(read.written.contains("// Not translated:\n// - hidden: it is a 'static' function, "
                                    "whose body isn't translated (api.h:1)\n"));
    }

    SECTION("An error under '--strict'") {
        const auto read{read_header(header, {.strict = true})};
        CHECK(UNWRAP(read.error) == clap::error::TRANSLATION_FAILED);
        CHECK(read.printed.contains("'hidden' is not translated: it is a 'static' function"));
        CHECK(read.written.empty());
    }

    SECTION("Nothing to say of a header that translates whole") {
        const auto read{read_header("int shown(void);\n", {.strict = true})};
        CHECK_FALSE(read.error);
        CHECK(read.printed.empty());
        CHECK_FALSE(read.written.contains("Not translated"));
    }
}

constexpr std::string_view HARD_RECORDS{R"(
struct flags { unsigned ready : 1; unsigned level : 7; };
struct mixed { int kind; unsigned a : 3; signed b : 5; char c; unsigned d : 20; unsigned e : 20; };
struct gaps { unsigned a : 3; unsigned : 2; unsigned b : 3; unsigned : 0; unsigned c : 4; };
struct wide { unsigned long long lo : 40; unsigned long long hi : 24; int tail; };
union ubits { unsigned flag : 1; unsigned byte : 8; int all; };
struct __attribute__((packed)) wire { char tag; int value; short crc; };
#pragma pack(push, 2)
struct pack2 { char tag; int value; long long big; };
#pragma pack(pop)
struct over { char tag; _Alignas(16) int value; char end; };
struct __attribute__((aligned(32))) cache { int a; char b; };
struct __attribute__((packed)) pbits { char tag; unsigned a : 4; unsigned b : 12; int after; };
struct nested { struct { unsigned x : 4; unsigned y : 4; } pair; struct wire w; };
struct onefield { char c; int loose __attribute__((packed)); };
void use(struct flags *a, struct mixed *b, struct gaps *c, struct wide *d, union ubits *e,
         struct wire *f, struct pack2 *g, struct over *h, struct cache *i, struct pbits *j,
         struct nested *k, struct onefield *l);
)"};

TEST_CASE("translate-c writes a run of bitfields as a flattened bit-packed field") {
    const auto source{translated(HARD_RECORDS, {.target = std::string{"x86_64-linux-gnu"}})};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const flags = extern struct { @[flatten] pub bits0: packed "
                        "struct(u32) { pub ready: u1, pub level: u7, _pad0: u24, }, };"));
    // A signed bitfield keeps its sign, and one another field follows ends where that starts
    CHECK(flat.contains("packed struct(u8) { pub a: u3, pub b: i5, }, pub c: c_char,"));
    // One C left unnamed only keeps its neighbors apart, and a width of zero ends the unit
    CHECK(flat.contains("pub a: u3, _pad"));
    CHECK(flat.contains("packed struct(u64) { pub lo: u40, pub hi: u24, }, pub tail: c_int,"));
    // Each of a union's bitfields is a field of its own
    CHECK(flat.contains("pub const ubits = extern union { @[flatten] bits"));
    CHECK(flat.contains("@assert(@offsetOf(mixed, \"c\") == 5);"));
    CHECK_FALSE(flat.contains("opaque {}"));
}

TEST_CASE("translate-c writes packed and aligned records as C lays them out") {
    const auto source{translated(HARD_RECORDS, {.target = std::string{"x86_64-linux-gnu"}})};
    INFO(source);
    const auto flat{flattened(source)};
    CHECK(flat.contains("pub const wire = extern packed struct { pub tag: c_char, pub value: "
                        "c_int, pub crc: c_short, };"));
    // `#pragma pack(2)` aligns each field to no more than 2
    CHECK(flat.contains("pub const pack2 = extern packed struct { pub tag: c_char, @[align(2)] pub "
                        "value: c_int, @[align(2)] pub big: c_longlong, };"));
    CHECK(flat.contains("pub tag: c_char, @[align(16)] pub value: c_int, pub end: c_char,"));
    // An alignment the record is given is its first field's
    CHECK(flat.contains(
        "pub const cache = extern struct { @[align(32)] pub a: c_int, pub b: c_char, };"));
    CHECK(flat.contains(
        "pub const onefield = extern packed struct { pub c: c_char, pub loose: c_int, };"));
    CHECK(flat.contains("@assert(@sizeOf(wire) == 7 and @alignOf(wire) == 1);"));
    CHECK(flat.contains("@assert(@sizeOf(pack2) == 14 and @alignOf(pack2) == 2);"));
    CHECK(flat.contains("@assert(@sizeOf(cache) == 32 and @alignOf(cache) == 32);"));
}

TEST_CASE("translate-c's records lay out as C's do on each ABI") {
    const std::string target{GENERATE("x86_64-linux-gnu",
                                      "x86_64-windows-gnu",
                                      "x86_64-windows-msvc",
                                      "aarch64-linux-gnu",
                                      "aarch64-macos",
                                      "i686-linux-gnu")};
    CAPTURE(target);
    const auto source{translated(HARD_RECORDS, {.target = target})};
    INFO(source);
    CHECK_FALSE(source.contains("opaque {}"));
    // The compiler checks every assertion of size, alignment and offset for that target
    CHECK(analyzes(source, target));
}

TEST_CASE("translate-c writes to the file '-o' names") {
    const tempdir dir{"translate_c_out"};
    dir.write("api.h", "int answer(void);\n");
    std::ostringstream   printed;
    std::ostringstream   written;
    cmd::translate_c_cmd cmd{
        {.header = dir.path / "api.h", .output = dir.path / "api.gh", .no_system_includes = true},
        printed,
        written};
    REQUIRE(cmd.execute());
    CHECK(written.str().empty());

    const std::ifstream in{dir.path / "api.gh"};
    std::ostringstream  text;
    text << in.rdbuf();
    CHECK(text.str().contains("pub extern const answer: extern fn(): c_int;"));
}

TEST_CASE("translate-c subcommand parser") {
    const mock_argv args{"ghoti",
                         "translate-c",
                         "api.h",
                         "-o",
                         "api.gh",
                         "-I",
                         "inc",
                         "-I",
                         "more",
                         "-D",
                         "LEVEL=3",
                         "-U",
                         "OLD",
                         "--isystem",
                         "sys",
                         "--include",
                         "before.h",
                         "--std",
                         "c11",
                         "--target",
                         "aarch64-unknown-linux-gnu",
                         "--no-system-includes",
                         "--allow",
                         "db_*",
                         "--block",
                         "db_hook",
                         "--lib",
                         "sqlite3",
                         "--no-nullability",
                         "--no-doc-comments",
                         "--no-layout-checks",
                         "--strict",
                         "--",
                         "-Wall",
                         "-fshort-enums"};
    clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
    auto            cmd{UNWRAP(parser.parse())};
    const auto&     opts{UNWRAP(cmd->as_opt<cmd::translate_c_cmd>()).get_opts()};
    CHECK(opts.header == "api.h");
    CHECK(UNWRAP(opts.output) == "api.gh");
    CHECK(opts.include_dirs == std::vector<std::string>{"inc", "more"});
    CHECK(opts.defines == std::vector<std::string>{"LEVEL=3"});
    CHECK(opts.undefines == std::vector<std::string>{"OLD"});
    CHECK(opts.system_include_dirs == std::vector<std::string>{"sys"});
    CHECK(opts.forced_includes == std::vector<std::string>{"before.h"});
    CHECK(opts.standard == "c11");
    CHECK(UNWRAP(opts.target) == "aarch64-unknown-linux-gnu");
    CHECK(opts.no_system_includes);
    CHECK(opts.allow == std::vector<std::string>{"db_*"});
    CHECK(opts.block == std::vector<std::string>{"db_hook"});
    CHECK(opts.library == "sqlite3");
    CHECK(opts.no_nullability);
    CHECK(opts.no_doc_comments);
    CHECK(opts.no_layout_checks);
    CHECK(opts.strict);
    CHECK(opts.clang_args == std::vector<std::string>{"-Wall", "-fshort-enums"});
}

} // namespace ghoti::tests
