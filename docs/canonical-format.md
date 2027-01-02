# Canonical keys: the `canonical` command (format 1)

`mariadb-lsp canonical` tells whether two texts of a view's query, of a check, generated
column, `DEFAULT`, `ON UPDATE` or partitioning expression, or of a table's whole
`PARTITION BY` clause, mean the same, where one of them is the form a MariaDB server stored. The server keeps only its own rewrite of these texts
(``select `t`.`id` AS `id` from `t` `` for `SELECT id FROM t`, `locate('@',n)` for
`INSTR(n,'@')`), so a text comparison cannot tell a rewrite from a change. msm_plugin
(mariadb-shell-plugins) asks for keys of the pairs its live comparison
(`msm.compare_live_schema`) could not settle. The plan is
[plans/canonical-keys.md](plans/canonical-keys.md).

```text
mariadb-lsp canonical --request REQUEST.json [--sql-mode LIST] [--version-id N]
mariadb-lsp canonical - < REQUEST.json
```

- The request is JSON, from `--request FILE`, or from a `FILE` or `-` (stdin) given as the
  input. The answer is one JSON object on stdout.
- **Exit:** 0 when the request could be read, also when items have no key (that is in the
  answer); 2 for usage errors, an unreadable file, or a request that is not format 1.
- **Detection:** a line starting `  canonical ` in `mariadb-lsp --help`. Binaries without the
  command exit 2 on it. The item kinds a binary keys are on a line of their own below it,
  `canonical kinds:` and the kinds separated by blanks (`canonical kinds: query expression
  partitioning`); a binary without that line keys `query` and `expression` only, and exits 2
  on a request holding another kind.
- `--sql-mode` is the `sql_mode` the texts are read with (`ANSI_QUOTES` changes what `"x"`
  is, `NO_BACKSLASH_ESCAPES` what `'\n'` is); the default is the server's default mode.

## Request

```json
{"format": 1,
 "database": "shop",
 "charset": "utf8mb4",
 "tables": [{"name": "t", "columns": [{"name": "id", "column_type": "int(11)"}, {"name": "a"}]}],
 "views": [{"name": "v", "columns": [], "definition": "SELECT id FROM t"}],
 "routines": [{"name": "twice", "kind": "function"}],
 "items": [
  {"id": "1", "kind": "query", "text": "SELECT id FROM t", "columns": null},
  {"id": "2", "kind": "query", "text": "select `t`.`id` AS `id` from `t`"},
  {"id": "3", "kind": "expression", "table": "t", "text": "INSTR(n, '@') = 0"},
  {"id": "4", "kind": "expression", "table": "t", "column": "a", "text": "1.0"},
  {"id": "5", "kind": "partitioning", "table": "t", "text": "PARTITION BY HASH (id) PARTITIONS 2"}
 ]}
```

| Member | Meaning |
| --- | --- |
| `format` | `1` |
| `database` | the schema the objects live in: a qualifier naming it is dropped (`shop.t` is `t`) |
| `charset` | the connection character set the objects were created with, what `CAST(x AS CHAR)` without a character set converts to; default `utf8mb4` |
| `tables` | outline table objects: only `name`, `columns[].name` and `columns[].column_type` are read |
| `views` | outline view objects, for a query that reads a view: `name`, `columns` (strings) and, when `columns` is empty, `definition`, whose output names are the view's columns |
| `routines` | outline routine objects: the `name` of each with `kind` `function` is a stored function a call may name |
| `items` | the texts to key |

An item:

| Member | Meaning |
| --- | --- |
| `id` | echoed in the answer |
| `kind` | `query`: a view's definition, its `SELECT` (or `WITH`, `VALUES`) with its `WITH ... CHECK OPTION` when it has one, as the outline's `definition` or what follows `AS` in `SHOW CREATE VIEW`. `expression`: one expression. `partitioning`: a table's `PARTITION BY` clause, as the outline's `partitioning` member or as it follows the table options in `SHOW CREATE TABLE` (a `/*!50100 ... */` around it is read as the server reads it) |
| `text` | the text |
| `columns` | `query`: the view's column list, or null / absent. `CREATE VIEW v (k, l) AS SELECT id, a` gives the key of ``select `t`.`id` AS `k`, `t`.`a` AS `l` ``, as the server stores it |
| `table` | `expression`, `partitioning`: the table whose columns the text names. For `partitioning`, its `column_type`s are also what a number in a `COLUMNS` value list is read by |
| `column` | `expression`: the column whose `DEFAULT` the text is. Needed for a `DEFAULT` that is a lone literal, which the server stores in the column's own form (`DOUBLE DEFAULT 1.0` as `DEFAULT 1`, `BIT(1) DEFAULT 0` as `DEFAULT b'0'`): the key is then the value in the column's type, from its `column_type` |

## Answer

```json
{"format": 1,
 "items": [
  {"id": "1", "key": "q1:select(...)", "reason": null},
  {"id": "3", "key": null, "reason": "unknown-function", "detail": "INSTR2"}
 ]}
```

One entry per item, in the request's order. `key` is a string, or null with a `reason`, and
then a `detail` for a person (what the reason is about).

**Keys are compared for equality and nothing else.** Equal keys mean the two texts mean the
same; different keys mean they differ, as far as the rules below know. A key is no SQL, its
form may change with any release, and keys are compared only between answers of one binary
(msm sends both texts of a pair in one request).

| `reason` | Meaning |
| --- | --- |
| `syntax-error` | the text does not parse, holds more than one statement, or is not one expression (`partitioning`: not one `PARTITION BY` clause) |
| `unknown-function` | a call of a function that is neither built in nor in `routines` |
| `unknown-table` | a table that is neither in `tables`, `views` nor a `WITH` of the query, whose columns a `*` or an unqualified column needs |
| `unresolved-column` | a column no table in scope has |
| `ambiguous-column` | an unqualified column more than one table in scope has |
| `unsupported` | a construct the key has no rule for (see below) |

No key never claims sameness: msm keeps such a pair as uncertain.

## What the key folds

The text is parsed with the server's grammar. Every rule below is one the server applies
itself when it stores the text, and it is applied to both texts, since the stored text is
SQL the server reads again.

- Case of keywords and names, quoting, spacing and comments; grouping parentheses; spellings
  the lexer treats as one word (`NOW()` and `CURRENT_TIMESTAMP`, `LOCALTIME` and `CURTIME()`,
  `SUBSTR` and `MID` and `SUBSTRING`, `DISTINCTROW` and `DISTINCT`, `!=` and `<>`, `&&` and
  `AND`).
- `AND` and `OR` chains, however nested; a bare column as an operand of `AND` or `OR` is
  `<column> <> 0`.
- `NOT` folded into what it negates: comparisons, `IS [NOT] NULL / TRUE / FALSE`, `[NOT] IN`,
  `[NOT] BETWEEN`, `[NOT] LIKE`, De Morgan over `AND` and `OR`; `NOT <column>` is
  `<column> = 0`. `x IN (y)` of one value is `x = y`.
- Literals by value: strings with escapes resolved and adjacent strings joined, `TRUE` and
  `FALSE` as `1` and `0`, `b'1'`, `X'01'` and `0x01` as one value, integers without leading
  zeros. A charset introducer stays.
- Calls of built-in functions by the item they build, with its arguments in the item's order,
  from the server's own builders (`scripts/gen_canonical_functions.py`,
  `canonical_functions.inc`): `INSTR(b, 'x')` and `locate('x', b)`, `LENGTH` and
  `octet_length`, `NVL` and `ifnull`, `CEIL` and `ceiling`. Keyword forms: `POSITION(a IN b)`
  is `locate(a, b)`, `ISNULL(x)` is `x IS NULL`, `SUBSTRING(x FROM p FOR n)` is `substr(x, p, n)`, `TRIM(LEADING FROM x)`
  is `ltrim(x)`, `ADDDATE`, `DATE_ADD`, `SUBDATE` and `DATE_SUB` are `x + INTERVAL ...` and
  `x - INTERVAL ...`, `MOD(a, b)` and `a % b` are `a MOD b`, `CONVERT(x, T)` is
  `CAST(x AS T)`, `BINARY x` is `CAST(x AS BINARY)`, `x->p` and `x->>p` are `json_extract`
  and `json_unquote(json_extract(...))`, `COUNT(*)` is `count(0)`, `+x` is `x`.
  `CAST(x AS CHAR)` takes the request's `charset`, `SIGNED INTEGER` is `SIGNED`. A stored
  function's qualifier naming `database` is dropped.
- Columns resolved to the table they belong to, by its alias or name, through the query's
  scopes (subqueries see the queries around them; a derived table does not see its
  siblings); `*` and `t.*` expanded from the catalog. A table alias equal to the table's
  name is dropped, as the server drops it.
- Each select item's output name, which is part of the key: the alias, else a column's own
  name as written, a string's value or `NULL`, else the item's text as written; a name over
  64 characters or ending in a blank is `Name_exp_<n>`, `n` the item's position in its own
  select list. Only the names a reader sees count: those of the view's first query, of a
  derived table and of a `WITH` without a column list.
- Joins: `t, u`, `t CROSS JOIN u` and `t JOIN u` are one join; `u RIGHT JOIN t ON c` is
  `t LEFT JOIN u ON c`; `USING (c)` and `NATURAL` are the `ON` of the columns, and an
  unqualified join column is the left table's.
- `LIMIT n OFFSET m` and `LIMIT m, n`; `ASC`; `SELECT ALL`; `FROM DUAL`; `WITH CHECK OPTION`
  and `WITH CASCADED CHECK OPTION`; the `LIMIT 1` the server adds to an `EXISTS` subquery;
  a named window used in `OVER w` is its definition; `GROUP_CONCAT` without `SEPARATOR` is
  `SEPARATOR ','`.

## What the key of a `PARTITION BY` clause folds

The server writes the clause back from what it understood (`generate_partition_syntax` in its
`sql_partition.cc`); the key is that form, with:

- The partitioning and subpartitioning expressions keyed by the rules above, against the
  item's `table`. `KEY` and `COLUMNS` column lists by name, case ignored, in their order; a
  name the table lacks is `unresolved-column`, a `table` the catalog lacks `unknown-table`.
  `KEY ALGORITHM = 2` and `MYSQL55` are the default (written as nothing), `ALGORITHM = 1` is
  `MYSQL51`.
- `PARTITIONS n` and `SUBPARTITIONS n` against the listed partitions and subpartitions: a
  count goes with a list only where nothing is listed, and is then 1 when not written (2 for
  `SYSTEM_TIME`).
- Partition and subpartition names, case ignored; the `PARTITION` keyword before a partition's
  name.
- `VALUES LESS THAN` and `VALUES IN` of `RANGE` and `LIST` by the integer the server computes
  and writes back: integers, `+`, `-`, `*`, `DIV`, and `TO_DAYS`, `TO_SECONDS`, `YEAR`,
  `MONTH`, `DAY` of a date literal (`TO_DAYS('2020-01-01')` is `737790`). `VALUES LESS THAN
  (MAXVALUE)` is `VALUES LESS THAN MAXVALUE`. In `VALUES IN`,
  `NULL` comes first, as the server writes it; the other values keep their order.
- `COLUMNS` values by value: a string as its value, a number for an integer column as the
  number; `(('a'), ('b'))` and `('a', 'b')` for one column.
- Partition options by name, in any order, the last of a name winning: `ENGINE` (the
  server writes the table's own for each partition; the table's engine is not part of this
  key), `TABLESPACE`, a `MAX_ROWS` or `MIN_ROWS` of 0 and a `NODEGROUP` of 65535 dropped as
  the server drops them (it keeps `NODEGROUP` modulo 65536).

## What has no key (`unsupported`)

A select alias named in `GROUP BY`, `HAVING` or `ORDER BY`; a column in the `ORDER BY` of a
`UNION`; `*` over a `RIGHT JOIN`, `USING` or `NATURAL` join (the server orders those columns
differently); `USING` or `NATURAL` over a nested join or a `RIGHT` join; variables and
parameters; optimizer hints; `||` under `PIPES_AS_CONCAT`; a window based on another; `NOT
NOT x` of a value that is not a truth value; `ALL` / `ANY` subqueries; a literal `DEFAULT`
without its column's `column_type`, or one whose stored form is not plain (temporal types, a
value the server rounds); a text nested deeper than 4000 levels.

In a `PARTITION BY` clause: a `RANGE` or `LIST` value other than the ones above (as
`UNIX_TIMESTAMP(...)`, which hangs on the time zone) or reaching 2^62; a `COLUMNS` value that is
no plain string, number or `NULL` (an expression, a temporal literal, a string with a charset
introducer), a number for a column without `column_type` or of a type other than an
integer, and a string for an integer column (the server refuses both); `DATA DIRECTORY`, `INDEX
DIRECTORY` and engine-defined partition options; options on a partition whose subpartitions
are listed; `RANGE COLUMNS ... INTERVAL`; every `SYSTEM_TIME INTERVAL`: the server stores `STARTS` as a
point in time and writes it back in the reading session's time zone, so a deploy and a read in
different time zones would key differently, and without `STARTS` it takes the time of the
`CREATE`. `SYSTEM_TIME` alone and `SYSTEM_TIME LIMIT n` have keys.
