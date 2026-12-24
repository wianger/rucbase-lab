%option caseless reentrant noyywrap nounput noinput nodefault

%{
#include <climits>
#include <cmath>
#include <cstdlib>
#include <memory>

#include "yacc.tab.h"

using Parser = yy::parser;
#define YY_DECL Parser::symbol_type yylex(yyscan_t yyscanner)
%}

%x COMMENT

%%
"/*"                { BEGIN(COMMENT); }
<COMMENT>"*/"       { BEGIN(INITIAL); }
<COMMENT>[^*]+|"*"  { }
<COMMENT><<EOF>>    { throw SyntaxError("unclosed comment"); }
"--".*|[ \t\r\n]+   { }

SHOW        { return Parser::make_SHOW(); }
BEGIN       { return Parser::make_TXN_BEGIN(); }
COMMIT      { return Parser::make_COMMIT(); }
ABORT|ROLLBACK { return Parser::make_ABORT(); }
TABLES      { return Parser::make_TABLES(); }
CREATE      { return Parser::make_CREATE(); }
TABLE       { return Parser::make_TABLE(); }
DROP        { return Parser::make_DROP(); }
DESC        { return Parser::make_DESC(); }
INSERT      { return Parser::make_INSERT(); }
INTO        { return Parser::make_INTO(); }
VALUES      { return Parser::make_VALUES(); }
DELETE      { return Parser::make_DELETE(); }
FROM        { return Parser::make_FROM(); }
WHERE       { return Parser::make_WHERE(); }
UPDATE      { return Parser::make_UPDATE(); }
SET         { return Parser::make_SET(); }
SELECT      { return Parser::make_SELECT(); }
INT         { return Parser::make_INT(); }
CHAR        { return Parser::make_CHAR(); }
FLOAT       { return Parser::make_FLOAT(); }
INDEX       { return Parser::make_INDEX(); }
AND         { return Parser::make_AND(); }
JOIN        { return Parser::make_JOIN(); }
HELP        { return Parser::make_HELP(); }
ORDER       { return Parser::make_ORDER(); }
BY          { return Parser::make_BY(); }
ASC         { return Parser::make_ASC(); }

">="        { return Parser::make_GEQ(); }
"<="        { return Parser::make_LEQ(); }
"<>"|"!="   { return Parser::make_NEQ(); }
"<"         { return Parser::make_LT(); }
">"         { return Parser::make_GT(); }
"="         { return Parser::make_EQ(); }
"("         { return Parser::make_LPAREN(); }
")"         { return Parser::make_RPAREN(); }
","         { return Parser::make_COMMA(); }
"."         { return Parser::make_DOT(); }
"*"         { return Parser::make_STAR(); }
";"         { return Parser::make_SEMICOLON(); }

[a-z][a-z0-9_]*     { return Parser::make_IDENTIFIER(yytext); }
'[^']*'             { return Parser::make_VALUE_STRING(std::string(yytext + 1, yyleng - 2)); }
[+-]?[0-9]+         {
    errno = 0;
    const long value = strtol(yytext, nullptr, 10);
    if (errno == ERANGE || value < INT_MIN || value > INT_MAX) {
        throw SyntaxError("integer out of range: " + std::string(yytext));
    }
    return Parser::make_VALUE_INT(static_cast<int>(value));
}
[+-]?[0-9]+\.[0-9]* {
    const float value = strtof(yytext, nullptr);
    if (std::isinf(value)) {
        throw SyntaxError("float out of range: " + std::string(yytext));
    }
    return Parser::make_VALUE_FLOAT(value);
}
<<EOF>>             { return Parser::make_END(); }
.                   { throw SyntaxError("unexpected character: " + std::string(yytext)); }
%%

Statement parse_sql(const std::string &sql) {
    yyscan_t scanner;
    if (yylex_init(&scanner) != 0) {
        throw UnixError();
    }
    std::unique_ptr<void, decltype(&yylex_destroy)> guard(scanner, yylex_destroy);
    yy_scan_bytes(sql.data(), static_cast<int>(sql.size()), scanner);
    Statement result;
    Parser(scanner, result).parse();
    return result;
}
