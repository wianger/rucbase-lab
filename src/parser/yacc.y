%skeleton "lalr1.cc"
%require "3.2"
%define api.value.type variant
%define api.value.automove
%define api.token.constructor
%define parse.error verbose
%param { void *scanner }
%parse-param { Statement &result }

%code requires {
#include "ast.h"
}

%code {
yy::parser::symbol_type yylex(void *scanner);

void yy::parser::error(const std::string &msg) {
    throw SyntaxError(msg.substr(msg.find(", ") + 2));  // 去掉bison自带的"syntax error, "前缀
}
}

%token SHOW TABLES CREATE TABLE DROP DESC INSERT INTO VALUES DELETE FROM ASC ORDER BY WHERE UPDATE SET SELECT
       INT CHAR FLOAT INDEX AND JOIN HELP TXN_BEGIN COMMIT ABORT
%token LEQ "<=" NEQ "<>" GEQ ">=" LT "<" GT ">" EQ "=" LPAREN "(" RPAREN ")" COMMA "," DOT "." STAR "*" SEMICOLON ";"
%token END 0 "end of input"
%token <std::string> IDENTIFIER VALUE_STRING
%token <int> VALUE_INT
%token <float> VALUE_FLOAT

%type <Statement> stmt
%type <ColDef> colDef
%type <std::vector<ColDef>> colDefs
%type <std::vector<std::string>> names tables
%type <Value> value
%type <std::vector<Value>> values
%type <TabCol> col
%type <std::vector<TabCol>> cols selector
%type <CompOp> op
%type <Condition> condition
%type <std::vector<Condition>> conditions where
%type <SetClause> setClause
%type <std::vector<SetClause>> setClauses
%type <std::optional<OrderBy>> orderBy
%type <bool> direction

%%
// 每条请求只能包含一条语句，多余的内容视为错误而不是忽略
start: %empty | stmt ";" { result = $1; };

stmt:
    HELP                                        { $$ = Help{}; }
|   SHOW TABLES                                 { $$ = ShowTables{}; }
|   DESC IDENTIFIER                             { $$ = DescTable{$2}; }
|   TXN_BEGIN                                   { $$ = TxnBegin{}; }
|   COMMIT                                      { $$ = TxnCommit{}; }
|   ABORT                                       { $$ = TxnAbort{}; }
|   CREATE TABLE IDENTIFIER "(" colDefs ")"     { $$ = CreateTable{$3, $5}; }
|   DROP TABLE IDENTIFIER                       { $$ = DropTable{$3}; }
|   CREATE INDEX IDENTIFIER "(" names ")"       { $$ = CreateIndex{$3, $5}; }
|   DROP INDEX IDENTIFIER "(" names ")"         { $$ = DropIndex{$3, $5}; }
|   INSERT INTO IDENTIFIER VALUES "(" values ")" { $$ = InsertStmt{$3, $6}; }
|   DELETE FROM IDENTIFIER where                { $$ = DeleteStmt{$3, $4}; }
|   UPDATE IDENTIFIER SET setClauses where      { $$ = UpdateStmt{$2, $4, $5}; }
|   SELECT selector FROM tables where orderBy   { $$ = SelectStmt{$2, $4, $5, $6}; }
;

colDefs: colDef { $$.push_back($1); } | colDefs "," colDef { $$ = $1; $$.push_back($3); };
colDef:
    IDENTIFIER INT                      { $$ = {$1, TYPE_INT, sizeof(int)}; }
|   IDENTIFIER FLOAT                    { $$ = {$1, TYPE_FLOAT, sizeof(float)}; }
|   IDENTIFIER CHAR "(" VALUE_INT ")"   { $$ = {$1, TYPE_STRING, $4}; }
;

names: IDENTIFIER { $$.push_back($1); } | names "," IDENTIFIER { $$ = $1; $$.push_back($3); };

tables:
    IDENTIFIER              { $$.push_back($1); }
|   tables "," IDENTIFIER   { $$ = $1; $$.push_back($3); }
|   tables JOIN IDENTIFIER  { $$ = $1; $$.push_back($3); }
;

values: value { $$.push_back($1); } | values "," value { $$ = $1; $$.push_back($3); };
value:
    VALUE_INT       { $$ = Value::of(TYPE_INT, $1); }
|   VALUE_FLOAT     { $$ = Value::of(TYPE_FLOAT, $1); }
|   VALUE_STRING    { $$ = {TYPE_STRING, $1}; }
;

selector: "*" { } | cols { $$ = $1; };
cols: col { $$.push_back($1); } | cols "," col { $$ = $1; $$.push_back($3); };
col: IDENTIFIER { $$ = {"", $1}; } | IDENTIFIER "." IDENTIFIER { $$ = {$1, $3}; };

where: %empty { } | WHERE conditions { $$ = $2; };
conditions: condition { $$.push_back($1); } | conditions AND condition { $$ = $1; $$.push_back($3); };
condition: col op value { $$ = {$1, $2, true, {}, $3}; } | col op col { $$ = {$1, $2, false, $3, {}}; };
op: "=" { $$ = OP_EQ; } | "<>" { $$ = OP_NE; } | "<" { $$ = OP_LT; } | ">" { $$ = OP_GT; }
|   "<=" { $$ = OP_LE; } | ">=" { $$ = OP_GE; };

setClauses: setClause { $$.push_back($1); } | setClauses "," setClause { $$ = $1; $$.push_back($3); };
setClause: IDENTIFIER "=" value { $$ = {$1, $3}; };

orderBy: %empty { } | ORDER BY col direction { $$ = OrderBy{$3, $4}; };
direction: %empty { $$ = false; } | ASC { $$ = false; } | DESC { $$ = true; };
%%
