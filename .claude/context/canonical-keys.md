# Canonical keys (P12)

Part of the project context; the index is [../PROJECT_CONTEXT.md](../PROJECT_CONTEXT.md).

`mariadb-lsp canonical` keys a view's query, an expression (check, generated column, `DEFAULT`, `ON UPDATE`, partitioning) or a table's whole `PARTITION BY` clause (kind `partitioning`, plan section 12) so that what was written and the server's stored rewrite of it (`SHOW CREATE VIEW` / `TABLE`) get the same key, and a change gets another. msm_plugin's live drift check (`msm.compare_live_schema`, mariadb-shell-plugins #175) sends the pairs its text comparison could not settle. Plan `docs/plans/canonical-keys.md`, contract `docs/canonical-format.md` (format 1).

## Files

- `libs/mariadblanguageserver/src/canonical.cc`, `include/mdbls/canonical.h`: the walker (`Canon`), the request reader and the answer writer.
- `src/canonical_functions.inc`: native function → item class and argument order, written by `scripts/gen_canonical_functions.py` from a server checkout's builders (`sql/item_create.cc`, `item_geofunc.cc`, plugins). Its `func_name()` column is for the reader only; the key uses the class. `NF(name)` rows are functions whose builder the script cannot read: keyed by name.
- `scripts/collect_rewrite_fixtures.py` → `tests/fixtures/rewrites/mariadb-<major.minor>.json` (`{id, kind, group, written, server, differs}`); connects through `--defaults-file`, never a password on the command line; creates and drops its own `mdbls_rewrites` database.
- Tests: `unittest/mariadblanguageserver/canonical_t.cc` (every fixture case's two sides give one key; each `differs` case another key; unit cases per rule and reason), `tests/e2e/test_canonical.py` (the CLI).

## Design

- The text is parsed as `CREATE VIEW mdbls_canonical AS <text>` or `SELECT <text>` with the request's sql_mode/version, turned into a small expression tree (`Ir`) and printed; keys are prefixed `q1:` / `e1:` / `p1:` (`key_prefix`).
- **Both sides get the same rules.** The stored text is SQL the server reads again, so a rule applies to the written and the stored form alike. A rule is only one the server applies itself, so it can make a rewrite equal, never a change. Where no rule is sure, there is no key, with a `reason` (`unknown-function`, `unknown-table`, `unresolved-column`, `ambiguous-column`, `unsupported`, `syntax-error`): a wrong "equal" is worse than no answer.
- Columns are resolved to their table through scopes built in `canonical.cc` (`Scope`, `Cte`, `resolve`); stars expanded from the request's tables/views/CTEs; output names follow the server's `make_valid_column_names` (`Name_exp_<n>` past 64 characters or with a trailing blank, `n` per select list).
- A view the query reads without a column list gets its names from parsing its `definition`; these are cached per key in `Context::view_names` by (name, depth), and recursion stops at depth 8.
- Keyword-built functions and operators (`POSITION`, `SUBSTRING`, `TRIM`, `ADDDATE`/`DATE_ADD`, `MOD`, `SOUNDS LIKE`, `->`/`->>`, `BINARY`) are mapped by hand in `keyword_call`, `trim`, `predicate`, `bit_expr`, `primary_expr`, `simple_expr`; every other grammar rule keeps its tokens (`g:<rule>`).
- An expression item whose `table` the catalog lacks fails with `unknown-table` as soon as it names a column. Non-string item ids are echoed as their JSON text.
- A `partitioning` item is parsed after `CREATE TABLE mdbls_canonical (mdbls_canonical INT) ` and keyed by `Canon::partitioning` (`p1:`), mirroring the server's `generate_partition_syntax` (`sql_partition.cc`): what it writes back is what is folded. RANGE/LIST values are computed (`value_of`: integers, `+ - * DIV`, `TO_DAYS`, `TO_SECONDS`, `YEAR`, `MONTH`, `DAY` of a date literal) in checked `long long` strictly inside ±2^62 (so a sum cannot overflow), no `__int128` (MSVC). Partition `ENGINE` is dropped: the table's engine is compared by msm elsewhere. Its column lists resolve through the same expression scope as `expression()` (`push_expression_scope`, `resolve`); each COLUMNS column's type is looked up once per clause (`m_part_types`).
- Partitioning folds checked against a server's `SHOW CREATE TABLE`: `VALUES LESS THAN (MAXVALUE)` is `MAXVALUE`; `NODEGROUP` is kept modulo 65536 and dropped at 65535; `NULL` first in `VALUES IN`; `PARTITIONS`/`SUBPARTITIONS` defaults (1, 2 for `SYSTEM_TIME`).
- Partitioning with no key on purpose: every `SYSTEM_TIME INTERVAL` (the server stores `STARTS` as a point in time and writes it back in the reading session's time zone; without `STARTS` it takes the time of the `CREATE`), so the uncertain entry stays uncertain rather than a false difference across time zones; a `TIME` literal or a `DATE` literal with a time as a date (`date_of`); a COLUMNS value of the wrong type for its column (number for a string/temporal column, string for an integer one: the server refuses both, error 1654); options on a partition whose subpartitions are listed (the server writes them on each subpartition that does not set the option itself; not folded).

## msm contract

msm detects the command by a `--help` line starting `  canonical `, and the kinds by the `canonical kinds:` line under it (blank-separated; a new kind is added to `Canonical_kind` and to `k_kinds` in `canonical.cc`, which `supported_canonical_kinds()` lists); exit 0 whenever the request was read (items without a key are in the answer), 2 for usage errors or a non-format-1 request. Equal keys drop an uncertain entry, different keys make it a difference, a null key leaves it uncertain. Members are only added in format 1. msm sends no `--sql-mode` yet (see next steps).

## Gotchas

- `ISNULL(x)` is the one native function the server writes back as an operator (`x is null`, `Item_func_isnull::print`); `native()` builds the `isnull` operator for it, so that `NOT` folds too.
- The texts of a request come from the outline. Its `collapse` (`text_util.h`) squeezes blanks outside strings, quoted names and line comments only: squeezed inside them, a string has another value and a query ends at its first `-- ` comment.
- String and hex/bit literals decode through `string_literal_value` / `hex_literal_bytes` in `text_util.h`, shared with `Catalog_fold::decode_string`, so keys and outline ENUM/SET values read a literal alike.
- `NO_BACKSLASH_ESCAPES` comes from `sql_mode_bits`, not a substring search.
- `ident_context` decides by `is_ident_wrapper`, a list of identifier-wrapping rules of its own (a third one besides `keywords.cc`'s `is_name_wrapper` and `semantic_tokens.cc`); a grammar change adding a wrapper must reach all three.
- In `join()`, take `m_scopes.back()` afresh after `table_ref`: a derived table pops and pushes scopes, so a reference held across it dangles.
- `Rewrite_fixture` expects a key for every pair except the cases in `k_no_key` (the two `SYSTEM_TIME INTERVAL` ones), counted per fixture file: a new no-key fixture case must be added there, and a rule that stops giving a key fails the test.
- A clause in `/*!50100 ... */`: the root's last token is `END_OF_INPUT`, whose end lies after the `*/`, so "the clause reaches the end" is checked by token (nothing but `END_OF_INPUT` after it), not by byte offset.
- New fixture cases can be collected without the command-line client (a hook may block it): run them in an MCP sandbox (`sandbox.deploy`, `db.execute_sql_script` from the MCP scratch folder) and merge the `SHOW CREATE` strings into the fixture in `cases()` order, keeping the other cases' recorded values.
