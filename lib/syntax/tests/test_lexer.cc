#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "syntax/builtins.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::tests {

using syntax::token_type_t;
using expected_lexeme = std::pair<token_type_t, std::string_view>;

namespace {

auto test_lexer(std::string_view input, std::initializer_list<expected_lexeme> expecteds) -> void {
    syntax::lexer l{input};
    for (const auto& [expected_tok, expected_slice] : expecteds) {
        const auto token{l.advance()};
        CHECK(expected_tok == token.type);
        CHECK(expected_slice == token.slice);
    }

    // Should be true regardless of caller putting END in their list
    const auto& end_tok{l.advance()};
    CHECK(end_tok.type == token_type_t::END);
    CHECK(end_tok.slice == "");
}

} // namespace

TEST_CASE("Lexing illegal characters") {
    syntax::lexer l{"月😭🎶"};
    for (auto it{l.begin()}; it != l.end(); ++it) { CHECK(it->type == token_type_t::ILLEGAL); }
}

TEST_CASE("A leading UTF-8 byte order mark is skipped") {
    test_lexer("\xEF\xBB\xBF"
               "const x",
               {
                   {token_type_t::CONSTANT, "const"},
                   {token_type_t::IDENT, "x"},
               });
}

TEST_CASE("An embedded NUL byte is illegal instead of ending the input early") {
    using namespace std::string_view_literals;
    test_lexer("a\0b"sv,
               {
                   {token_type_t::IDENT, "a"},
                   {token_type_t::ILLEGAL, "\0"sv},
                   {token_type_t::IDENT, "b"},
               });
}

TEST_CASE("Unrecognized escapes make string and raw identifier literals illegal") {
    test_lexer(R"("\q" @"\q")",
               {
                   {token_type_t::ILLEGAL, R"("\q")"},
                   {token_type_t::ILLEGAL, R"(@"\q")"},
               });
}

TEST_CASE("Lexing symbols") {
    test_lexer("=+(){}[],;: !?-/*<>_",
               {
                   {token_type_t::ASSIGN, "="},     {token_type_t::PLUS, "+"},
                   {token_type_t::LPAREN, "("},     {token_type_t::RPAREN, ")"},
                   {token_type_t::LBRACE, "{"},     {token_type_t::RBRACE, "}"},
                   {token_type_t::LBRACKET, "["},   {token_type_t::RBRACKET, "]"},
                   {token_type_t::COMMA, ","},      {token_type_t::SEMICOLON, ";"},
                   {token_type_t::COLON, ":"},      {token_type_t::BANG, "!"},
                   {token_type_t::QUESTION, "?"},   {token_type_t::MINUS, "-"},
                   {token_type_t::SLASH, "/"},      {token_type_t::STAR, "*"},
                   {token_type_t::LT, "<"},         {token_type_t::GT, ">"},
                   {token_type_t::UNDERSCORE, "_"},
               });
}

TEST_CASE("Postfix unwrap operators do not disturb neighboring tokens") {
    test_lexer("a?.b",
               {
                   {token_type_t::IDENT, "a"},
                   {token_type_t::QUESTION, "?"},
                   {token_type_t::DOT, "."},
                   {token_type_t::IDENT, "b"},
               });

    // `!` stays greedy: `!=` is still a single not-equal token
    test_lexer("a! != b!",
               {
                   {token_type_t::IDENT, "a"},
                   {token_type_t::BANG, "!"},
                   {token_type_t::NEQ, "!="},
                   {token_type_t::IDENT, "b"},
                   {token_type_t::BANG, "!"},
               });
}

TEST_CASE("Lexing identifiers with leading underscores") {
    test_lexer("_foo __bar _123 _",
               {
                   {token_type_t::IDENT, "_foo"},
                   {token_type_t::IDENT, "__bar"},
                   {token_type_t::IDENT, "_123"},
                   {token_type_t::UNDERSCORE, "_"},
               });
}

TEST_CASE("Word operators only match on a whole-word boundary") {
    test_lexer("origin order andy android or_x and2",
               {
                   {token_type_t::IDENT, "origin"},
                   {token_type_t::IDENT, "order"},
                   {token_type_t::IDENT, "andy"},
                   {token_type_t::IDENT, "android"},
                   {token_type_t::IDENT, "or_x"},
                   {token_type_t::IDENT, "and2"},
               });

    test_lexer("a and b or c",
               {
                   {token_type_t::IDENT, "a"},
                   {token_type_t::BOOLEAN_AND, "and"},
                   {token_type_t::IDENT, "b"},
                   {token_type_t::BOOLEAN_OR, "or"},
                   {token_type_t::IDENT, "c"},
               });
}

TEST_CASE("Lexing basic language snippet") {
    test_lexer("const five = 5;\n"
               "let ten = 10;\n\n"
               "let add = fn(x: i32, y: i32): i32 {\n"
               "   return x + y;\n"
               "};\n\n"
               "let result = add(five, ten);\n"
               "let fs: f64 = 4.2;",
               {
                   {token_type_t::CONSTANT, "const"}, {token_type_t::IDENT, "five"},
                   {token_type_t::ASSIGN, "="},       {token_type_t::INT_10, "5"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "ten"},      {token_type_t::ASSIGN, "="},
                   {token_type_t::INT_10, "10"},      {token_type_t::SEMICOLON, ";"},
                   {token_type_t::LET, "let"},        {token_type_t::IDENT, "add"},
                   {token_type_t::ASSIGN, "="},       {token_type_t::FUNCTION, "fn"},
                   {token_type_t::LPAREN, "("},       {token_type_t::IDENT, "x"},
                   {token_type_t::COLON, ":"},        {token_type_t::INT_TYPE, "i32"},
                   {token_type_t::COMMA, ","},        {token_type_t::IDENT, "y"},
                   {token_type_t::COLON, ":"},        {token_type_t::INT_TYPE, "i32"},
                   {token_type_t::RPAREN, ")"},       {token_type_t::COLON, ":"},
                   {token_type_t::INT_TYPE, "i32"},   {token_type_t::LBRACE, "{"},
                   {token_type_t::RETURN, "return"},  {token_type_t::IDENT, "x"},
                   {token_type_t::PLUS, "+"},         {token_type_t::IDENT, "y"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::RBRACE, "}"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "result"},   {token_type_t::ASSIGN, "="},
                   {token_type_t::IDENT, "add"},      {token_type_t::LPAREN, "("},
                   {token_type_t::IDENT, "five"},     {token_type_t::COMMA, ","},
                   {token_type_t::IDENT, "ten"},      {token_type_t::RPAREN, ")"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "fs"},       {token_type_t::COLON, ":"},
                   {token_type_t::F64_TYPE, "f64"},   {token_type_t::ASSIGN, "="},
                   {token_type_t::REAL, "4.2"},       {token_type_t::SEMICOLON, ";"},
               });
}

TEST_CASE("Lexing numbers") {
    test_lexer("0 123 3.14 42.0 1e20 1.e-3 2.3901E4f32 1e.",
               {
                   {token_type_t::INT_10, "0"},
                   {token_type_t::INT_10, "123"},
                   {token_type_t::REAL, "3.14"},
                   {token_type_t::REAL, "42.0"},
                   {token_type_t::REAL, "1e20"},
                   {token_type_t::REAL, "1.e-3"},
                   {token_type_t::REAL, "2.3901E4f32"},
                   {token_type_t::ILLEGAL, "1e"},
                   {token_type_t::DOT, "."},
               });
}

TEST_CASE("Digits after a member `.` are a tuple element index") {
    test_lexer("t.0.1 x.5 f().12.len",
               {
                   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "0"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "1"},
                   {token_type_t::IDENT, "x"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "5"},
                   {token_type_t::IDENT, "f"},
                   {token_type_t::LPAREN, "("},
                   {token_type_t::RPAREN, ")"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "12"},
                   {token_type_t::DOT, "."},
                   {token_type_t::IDENT, "len"},
               });

    // No fraction, exponent, prefix, separator or suffix
    test_lexer("t.0e1 t.0x1F t.1_0 t.2u8",
               {
                   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},
                   {token_type_t::ILLEGAL, "0e1"},
                   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},
                   {token_type_t::ILLEGAL, "0x1F"},
                   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},
                   {token_type_t::ILLEGAL, "1_0"},
                   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},
                   {token_type_t::ILLEGAL, "2u8"},
               });
}

TEST_CASE("Element index lexing leaves floats and ranges alone") {
    test_lexer("1.5 0..1 x[1..] t.0..t.1 a.0 .. 2.5 t.0 // c\n.1",
               {
                   {token_type_t::REAL, "1.5"},   {token_type_t::INT_10, "0"},
                   {token_type_t::DOT_DOT, ".."}, {token_type_t::INT_10, "1"},
                   {token_type_t::IDENT, "x"},    {token_type_t::LBRACKET, "["},
                   {token_type_t::INT_10, "1"},   {token_type_t::DOT_DOT, ".."},
                   {token_type_t::RBRACKET, "]"}, {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},      {token_type_t::INT_10, "0"},
                   {token_type_t::DOT_DOT, ".."}, {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},      {token_type_t::INT_10, "1"},
                   {token_type_t::IDENT, "a"},    {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "0"},   {token_type_t::DOT_DOT, ".."},
                   {token_type_t::REAL, "2.5"},   {token_type_t::IDENT, "t"},
                   {token_type_t::DOT, "."},      {token_type_t::INT_10, "0"},
                   {token_type_t::COMMENT, " c"}, {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "1"},
               });
}

TEST_CASE("Lexing illegal floats") {
    // Suffix characters attach to the number; the parser validates the suffix grammar.
    test_lexer(".0 1..2 3.4.5 5f32",
               {
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "0"},
                   {token_type_t::INT_10, "1"},
                   {token_type_t::DOT_DOT, ".."},
                   {token_type_t::INT_10, "2"},
                   {token_type_t::REAL, "3.4"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "5"},
                   {token_type_t::REAL, "5f32"},
               });
}

TEST_CASE("Lexing hex floats") {
    test_lexer(
        "0x1.8p3 0X1P-4 0xA.Bp+2f32 0x1.f 0xF_F.8_0p1_0 0x1p3a 0xp3 0x1.p3 0x1..2 0x1.len 0b1.1",
        {
            {token_type_t::REAL, "0x1.8p3"},
            {token_type_t::REAL, "0X1P-4"},
            {token_type_t::REAL, "0xA.Bp+2f32"},
            {token_type_t::REAL, "0x1.f"},
            {token_type_t::REAL, "0xF_F.8_0p1_0"},
            {token_type_t::ILLEGAL, "0x1p3a"},
            {token_type_t::ILLEGAL, "0x"},
            {token_type_t::IDENT, "p3"},
            {token_type_t::INT_16, "0x1"},
            {token_type_t::DOT, "."},
            {token_type_t::IDENT, "p3"},
            {token_type_t::INT_16, "0x1"},
            {token_type_t::DOT_DOT, ".."},
            {token_type_t::INT_10, "2"},
            {token_type_t::INT_16, "0x1"},
            {token_type_t::DOT, "."},
            {token_type_t::IDENT, "len"},
            {token_type_t::INT_2, "0b1"},
            {token_type_t::DOT, "."},
            {token_type_t::INT_10, "1"},
        });
}

TEST_CASE("Lexing signed int variants") {
    test_lexer("0b1010 0o17 0O17 42 0x2A 0X2A 0b 0x 0o",
               {
                   {token_type_t::INT_2, "0b1010"},
                   {token_type_t::INT_8, "0o17"},
                   {token_type_t::INT_8, "0O17"},
                   {token_type_t::INT_10, "42"},
                   {token_type_t::INT_16, "0x2A"},
                   {token_type_t::INT_16, "0X2A"},
                   {token_type_t::ILLEGAL, "0b"},
                   {token_type_t::ILLEGAL, "0x"},
                   {token_type_t::ILLEGAL, "0o"},
               });
}

TEST_CASE("Lexing int suffixes attach to the number token") {
    test_lexer("0b1010u8 0b1010uz 0o17i9 0o17uz 42u32 42UZ 0x2Au64 123u16foo 0bu 0xu",
               {
                   {token_type_t::INT_2, "0b1010u8"},
                   {token_type_t::INT_2, "0b1010uz"},
                   {token_type_t::INT_8, "0o17i9"},
                   {token_type_t::INT_8, "0o17uz"},
                   {token_type_t::INT_10, "42u32"},
                   {token_type_t::INT_10, "42UZ"},
                   {token_type_t::INT_16, "0x2Au64"},
                   {token_type_t::INT_10, "123u16foo"},
                   {token_type_t::ILLEGAL, "0b"},
                   {token_type_t::IDENT, "u"},
                   {token_type_t::ILLEGAL, "0x"},
                   {token_type_t::IDENT, "u"},
               });
}

TEST_CASE("Lexing int bit-width variants") {
    test_lexer("2 2i64 2z 2u8 2uz",
               {
                   {token_type_t::INT_10, "2"},
                   {token_type_t::INT_10, "2i64"},
                   {token_type_t::INT_10, "2z"},
                   {token_type_t::INT_10, "2u8"},
                   {token_type_t::INT_10, "2uz"},
               });
}

TEST_CASE("Lexing underscore-separated numbers") {
    test_lexer("0_1 123_2 3.14_159 42.0_11f32 0b11_00_11 0xEEEE_FFFFuz 0o7_233u8",
               {
                   {token_type_t::INT_10, "0_1"},
                   {token_type_t::INT_10, "123_2"},
                   {token_type_t::REAL, "3.14_159"},
                   {token_type_t::REAL, "42.0_11f32"},
                   {token_type_t::INT_2, "0b11_00_11"},
                   {token_type_t::INT_16, "0xEEEE_FFFFuz"},
                   {token_type_t::INT_8, "0o7_233u8"},
               });
}

TEST_CASE("Lexing illegal underscored numbers") {
    test_lexer("1234_.1 121.3_ _12",
               {
                   {token_type_t::ILLEGAL, "1234_"},
                   {token_type_t::DOT, "."},
                   {token_type_t::INT_10, "1"},
                   {token_type_t::ILLEGAL, "121.3_"},
                   {token_type_t::IDENT, "_12"},
               });
}

TEST_CASE("Lexing keywords") {
    test_lexer("and or pub extern export volatile mut let comptime "
               "i32 i64 isize u32 u64 usize f32 f64 u8 bool void type test asm",
               {
                   {token_type_t::BOOLEAN_AND, "and"},   {token_type_t::BOOLEAN_OR, "or"},
                   {token_type_t::PUBLIC, "pub"},        {token_type_t::EXTERN, "extern"},
                   {token_type_t::EXPORT, "export"},     {token_type_t::VOLATILE, "volatile"},
                   {token_type_t::MUT, "mut"},           {token_type_t::LET, "let"},
                   {token_type_t::COMPTIME, "comptime"}, {token_type_t::INT_TYPE, "i32"},
                   {token_type_t::INT_TYPE, "i64"},      {token_type_t::ISIZE_TYPE, "isize"},
                   {token_type_t::INT_TYPE, "u32"},      {token_type_t::INT_TYPE, "u64"},
                   {token_type_t::USIZE_TYPE, "usize"},  {token_type_t::F32_TYPE, "f32"},
                   {token_type_t::F64_TYPE, "f64"},      {token_type_t::INT_TYPE, "u8"},
                   {token_type_t::BOOL_TYPE, "bool"},    {token_type_t::VOID_TYPE, "void"},
                   {token_type_t::TYPE_TYPE, "type"},    {token_type_t::TEST, "test"},
                   {token_type_t::ASM, "asm"},
               });
}

TEST_CASE("Lexing `using` as a plain identifier") {
    test_lexer("using", {{token_type_t::IDENT, "using"}});
}

TEST_CASE("Lexing interface / impl / dyn keywords") {
    test_lexer("impl interface dyn",
               {
                   {token_type_t::IMPL, "impl"},
                   {token_type_t::INTERFACE, "interface"},
                   {token_type_t::DYN, "dyn"},
               });
}

TEST_CASE("Lexing comments") {
    test_lexer("const five = 5;\n"
               "let ten_10 = 10;\n\n"
               "// BOL\n"
               "let result = add(five, ten); // EOL\n"
               "let four_and_some = 4.2f32;",
               {
                   {token_type_t::CONSTANT, "const"}, {token_type_t::IDENT, "five"},
                   {token_type_t::ASSIGN, "="},       {token_type_t::INT_10, "5"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "ten_10"},   {token_type_t::ASSIGN, "="},
                   {token_type_t::INT_10, "10"},      {token_type_t::SEMICOLON, ";"},
                   {token_type_t::COMMENT, " BOL"},   {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "result"},   {token_type_t::ASSIGN, "="},
                   {token_type_t::IDENT, "add"},      {token_type_t::LPAREN, "("},
                   {token_type_t::IDENT, "five"},     {token_type_t::COMMA, ","},
                   {token_type_t::IDENT, "ten"},      {token_type_t::RPAREN, ")"},
                   {token_type_t::SEMICOLON, ";"},    {token_type_t::COMMENT, " EOL"},
                   {token_type_t::LET, "let"},        {token_type_t::IDENT, "four_and_some"},
                   {token_type_t::ASSIGN, "="},       {token_type_t::REAL, "4.2f32"},
                   {token_type_t::SEMICOLON, ";"},
               });
}

TEST_CASE("Lexing character literals") {
    test_lexer("if'e' else'\\'\nreturn'\\r' break'\\n'\n"
               "continue'\\0' for'\\'' while'\\\\' const''\n"
               "let'asd'",
               {
                   {token_type_t::IF, "if"},
                   {token_type_t::CHAR, "'e'"},
                   {token_type_t::ELSE, "else"},
                   {token_type_t::ILLEGAL, "'\\'"},
                   {token_type_t::RETURN, "return"},
                   {token_type_t::CHAR, "'\\r'"},
                   {token_type_t::BREAK, "break"},
                   {token_type_t::CHAR, "'\\n'"},
                   {token_type_t::CONTINUE, "continue"},
                   {token_type_t::CHAR, "'\\0'"},
                   {token_type_t::FOR, "for"},
                   {token_type_t::CHAR, "'\\''"},
                   {token_type_t::WHILE, "while"},
                   {token_type_t::CHAR, "'\\\\'"},
                   {token_type_t::CONSTANT, "const"},
                   {token_type_t::CHAR, "''"},
                   {token_type_t::LET, "let"},
                   {token_type_t::CHAR, "'asd'"},
               });
}

TEST_CASE("A quote and a name that no quote closes are a region") {
    test_lexer("&'r T<'a_1>'r' 'static",
               {
                   {token_type_t::BW_AND, "&"},
                   {token_type_t::REGION, "'r"},
                   {token_type_t::IDENT, "T"},
                   {token_type_t::LT, "<"},
                   {token_type_t::REGION, "'a_1"},
                   {token_type_t::GT, ">"},
                   {token_type_t::CHAR, "'r'"},
                   {token_type_t::REGION, "'static"},
               });
}

TEST_CASE("A string literal ends on its own line") {
    // The line after an open string is lexed as code, so one missing quote costs one line
    test_lexer("let a = \"open;\nlet b = \"closed\";",
               {
                   {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "a"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::ILLEGAL, "\"open;"},
                   {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "b"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::STRING, "\"closed\""},
                   {token_type_t::SEMICOLON, ";"},
               });
    // A backslash can't carry a string onto the next line either
    test_lexer("\"open\\\nx", {{token_type_t::ILLEGAL, "\"open\\"}, {token_type_t::IDENT, "x"}});
    test_lexer("\"open\r\nx", {{token_type_t::ILLEGAL, "\"open"}, {token_type_t::IDENT, "x"}});
}

TEST_CASE("Lexing string literals") {
    test_lexer(
        R"("This is a string";const five = "Hello, World!";let ten: [:0]u8 = "Hello\n, World!\0";let one = "Hello, World!;)",
        {
            {token_type_t::STRING, R"("This is a string")"},
            {token_type_t::SEMICOLON, ";"},
            {token_type_t::CONSTANT, "const"},
            {token_type_t::IDENT, "five"},
            {token_type_t::ASSIGN, "="},
            {token_type_t::STRING, R"("Hello, World!")"},
            {token_type_t::SEMICOLON, ";"},
            {token_type_t::LET, "let"},
            {token_type_t::IDENT, "ten"},
            {token_type_t::COLON, ":"},
            {token_type_t::LBRACKET, "["},
            {token_type_t::NULL_TERMINATED, ":0"},
            {token_type_t::RBRACKET, "]"},
            {token_type_t::INT_TYPE, "u8"},
            {token_type_t::ASSIGN, "="},
            {token_type_t::STRING, R"("Hello\n, World!\0")"},
            {token_type_t::SEMICOLON, ";"},
            {token_type_t::LET, "let"},
            {token_type_t::IDENT, "one"},
            {token_type_t::ASSIGN, "="},
            {token_type_t::ILLEGAL, R"("Hello, World!;)"},
        });
}

TEST_CASE("Lexing raw identifiers") {
    SECTION(R"(A raw identifier keeps its full `@"..."` lexeme)") {
        test_lexer(R"(@"fn" @"i32" @"a b" @"has\"quote")",
                   {
                       {token_type_t::IDENT, R"(@"fn")"},
                       {token_type_t::IDENT, R"(@"i32")"},
                       {token_type_t::IDENT, R"(@"a b")"},
                       {token_type_t::IDENT, R"(@"has\"quote")"},
                   });
    }

    SECTION("`@name` without a quote is still the builtin path") {
        test_lexer(R"(@sizeOf @"sizeOf")",
                   {
                       {token_type_t::BUILTIN, "@sizeOf"},
                       {token_type_t::IDENT, R"(@"sizeOf")"},
                   });
    }

    SECTION(R"(Unterminated forms surface as ILLEGAL with the `@"` prefix intact)") {
        test_lexer(R"(@"open)", {{token_type_t::ILLEGAL, R"(@"open)"}});
        test_lexer("@\"newline\n", {{token_type_t::ILLEGAL, "@\"newline"}});
    }
}

TEST_CASE("Lexing multiline string literals") {
    test_lexer("const five = \\\\Multiline stringing\n"
               ";\n"
               "let ten = \\\\Multiline stringing\n"
               "\\\\Continuation\n"
               ";\n"
               "const one = \\\\Nesting \" \' \\ [] const var\n"
               "\\\\\n"
               ";\n",
               {
                   {token_type_t::CONSTANT, "const"},
                   {token_type_t::IDENT, "five"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::MULTILINE_STRING, "Multiline stringing"},
                   {token_type_t::SEMICOLON, ";"},
                   {token_type_t::LET, "let"},
                   {token_type_t::IDENT, "ten"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::MULTILINE_STRING, "Multiline stringing\n\\\\Continuation"},
                   {token_type_t::SEMICOLON, ";"},
                   {token_type_t::CONSTANT, "const"},
                   {token_type_t::IDENT, "one"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::MULTILINE_STRING, "Nesting \" \' \\ [] const var\n\\\\"},
                   {token_type_t::SEMICOLON, ";"},
               });
}

TEST_CASE("Lexing multiline string literals with indented continuations") {
    test_lexer(R"(const s = \\First line
    \\Second line
    \\    still indented
    ;
)",
               {
                   {token_type_t::CONSTANT, "const"},
                   {token_type_t::IDENT, "s"},
                   {token_type_t::ASSIGN, "="},
                   {token_type_t::MULTILINE_STRING,
                    "First line\n    \\\\Second line\n    \\\\    still indented"},
                   {token_type_t::SEMICOLON, ";"},
               });
}

TEST_CASE("Lexing pointers and references") {
    test_lexer("& &mut * ^ ^mut nullptr",
               {
                   {token_type_t::BW_AND, "&"},
                   {token_type_t::AND_MUT, "&mut"},
                   {token_type_t::STAR, "*"},
                   {token_type_t::CARET, "^"},
                   {token_type_t::CARET_MUT, "^mut"},
                   {token_type_t::NULLPTR, "nullptr"},
               });
}

TEST_CASE("Lexing `mut?` references and pointers") {
    test_lexer("&mut? ^mut? &mut ?",
               {
                   {token_type_t::AND_MUT_POLY, "&mut?"},
                   {token_type_t::CARET_MUT_POLY, "^mut?"},
                   {token_type_t::AND_MUT, "&mut"},
                   {token_type_t::QUESTION, "?"},
               });
}

TEST_CASE("A word operator doesn't cut a longer name short") {
    test_lexer("&mutex ^mutable &mut_x",
               {
                   {token_type_t::BW_AND, "&"},
                   {token_type_t::IDENT, "mutex"},
                   {token_type_t::CARET, "^"},
                   {token_type_t::IDENT, "mutable"},
                   {token_type_t::BW_AND, "&"},
                   {token_type_t::IDENT, "mut_x"},
               });
}

TEST_CASE("Lexing compiler builtins & Lexer resetting") {
    // Every builtin lexes as one `BUILTIN` token; `@cfg` and `@cfgValue` keep their own
    std::vector<syntax::typed_identifier> expecteds;
    expecteds.reserve(syntax::ALL_BUILTINS.size());
    for (const auto& builtin : syntax::ALL_BUILTINS) {
        expecteds.emplace_back<syntax::typed_identifier>({builtin.name, token_type_t::BUILTIN});
    }
    expecteds.insert(expecteds.end(),
                     syntax::builtins::SPECIAL_FORMS.begin(),
                     syntax::builtins::SPECIAL_FORMS.end());

    std::string input;
    std::ranges::for_each(expecteds, [&input](const auto& lexeme) -> void {
        input.append(lexeme.name);
        input.push_back(' ');
    });
    syntax::lexer l{input};

    for (const auto& [expected_slice, expected_tt] : expecteds) {
        const auto token{l.advance()};
        CHECK(expected_tt == token.type);
        CHECK(expected_slice == token.slice);
    }
}

TEST_CASE("Lexing illegal builtin") {
    const std::string_view input{"@run"};
    syntax::lexer          l{input};
    const auto             illegal{l.advance()};
    CHECK(token_type_t::ILLEGAL == illegal.type);
    CHECK(input == illegal.slice);
}

TEST_CASE("Lexer tags `///` and `//!` distinctly from plain comments") {
    syntax::lexer l{R"(// plain
/// doc line
//! module line
//// still plain
)"};

    const auto first{l.advance()};
    CHECK(first.type == token_type_t::COMMENT);

    auto doc{l.advance()};
    CHECK(doc.type == token_type_t::DOC_COMMENT);
    CHECK(doc.slice == "doc line");

    auto mod{l.advance()};
    CHECK(mod.type == token_type_t::MODULE_DOC_COMMENT);
    CHECK(mod.slice == "module line");

    const auto still_plain{l.advance()};
    CHECK(still_plain.type == token_type_t::COMMENT);
}

} // namespace ghoti::tests
