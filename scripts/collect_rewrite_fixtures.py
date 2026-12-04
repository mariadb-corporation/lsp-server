#!/usr/bin/env python3
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is distributed in the hope that it will be useful,  but
# WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
# the GNU General Public License, version 2.0, for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation, Inc.,
# 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA

"""Writes tests/fixtures/rewrites/mariadb-<major.minor>.json: what a MariaDB
server stores for a view or a table, next to what was written.

A one-shot tool like gen_builtin_functions.py: run it by hand against a
scratch server, commit the output, and never from the build or the tests.
See docs/plans/canonical-keys.md.

    scripts/collect_rewrite_fixtures.py --defaults-file ~/scratch.cnf
    scripts/collect_rewrite_fixtures.py --defaults-file ~/scratch.cnf --cases-only

The server is reached with the `mariadb` command-line client, its connection
options (user, host, port or socket, password) read from the option file
given: never from this script's arguments, so no password is on a command
line. The account needs CREATE, DROP, CREATE VIEW and SHOW VIEW on the
database the script creates and drops (--database, default
mdbls_rewrites), and nothing else. Use a sandbox: the script refuses a
database that exists.

For every case the script runs SETUP, then the case's statement, then the
SHOW CREATE of what it made, in a database created with CHARACTER SET
utf8mb4 and the server's default sql_mode. It records:

- view cases: the CREATE VIEW written and SHOW CREATE VIEW's statement;
- table cases (checks, generated columns, defaults, partitioning): the
  CREATE TABLE written and SHOW CREATE TABLE's statement.

The DEFINER clause is taken out of what the server gives, so the fixture
does not depend on the account. A statement the server refuses is recorded
with `server: null` and its error, and the unit test leaves it out.

Each case has a `group` (what server rewrite it covers) and may name
`differs`: the ids of cases whose server form must give another key (the
keys must tell a real change from a rewrite). --cases-only writes the
cases without a server, to review the list.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "fixtures",
                       "rewrites")

# The tables every case may read. Written once at the top of the fixture;
# the unit test outlines them before each case, so names resolve as they do
# for the server.
SETUP = """\
CREATE TABLE t (
  id INT PRIMARY KEY,
  a INT,
  b VARCHAR(20),
  c JSON,
  d DATETIME,
  e DECIMAL(10,2),
  f DOUBLE
);
CREATE TABLE u (
  id INT PRIMARY KEY,
  t_id INT,
  x VARCHAR(20),
  y INT
);
CREATE TABLE w (
  id INT PRIMARY KEY,
  name VARCHAR(40)
);
CREATE SEQUENCE s;
CREATE FUNCTION twice(v INT) RETURNS INT DETERMINISTIC RETURN v * 2;
"""

# (id, group, SELECT) for views: CREATE VIEW v_<id> AS <SELECT>
VIEWS = [
    # Names: qualified by their table, aliased with their name
    ("col", "names", "SELECT id FROM t"),
    ("col_q", "names", "SELECT t.id FROM t"),
    ("col_schema", "names", "SELECT mdbls_rewrites.t.id FROM mdbls_rewrites.t"),
    ("col_alias", "names", "SELECT id AS i FROM t"),
    ("col_alias_noas", "names", "SELECT id i FROM t"),
    ("col_quoted", "names", "SELECT `id`, `a` FROM `t`"),
    ("col_case", "names", "SELECT ID, A FROM T"),
    ("table_alias", "names", "SELECT x.id FROM t AS x"),
    ("table_alias_noas", "names", "SELECT x.id FROM t x"),
    ("star", "names", "SELECT * FROM t"),
    ("star_q", "names", "SELECT t.* FROM t"),
    ("star_join", "names", "SELECT * FROM w JOIN (SELECT t_id, x FROM u) AS d ON d.t_id = w.id"),
    ("star_q_join", "names", "SELECT u.*, t.a FROM t JOIN u ON u.t_id = t.id"),
    ("col_list", "names", "SELECT id, a FROM t"),
    # A select item's name where it is not a column: the text as written
    ("expr_name", "names", "SELECT a + 1 FROM t"),
    ("expr_name_spaced", "names", "SELECT a+1 FROM t"),
    ("expr_name_func", "names", "SELECT UPPER(b) FROM t"),
    ("expr_name_literal", "names", "SELECT 1, 'x', NULL FROM t"),
    ("expr_name_long", "names",
     "SELECT a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + 1 "
     "FROM t"),
    ("view_columns", "names", "SELECT id, a FROM t"),  # with a column list, see VIEW_COLUMN_LISTS
    # Literals and operators
    ("lit_string_dq", "literals", 'SELECT "x" AS l FROM t'),
    ("lit_string_esc", "literals", "SELECT 'it''s', 'a\\'b' FROM t"),
    ("lit_introducer", "literals", "SELECT _latin1'x' AS l FROM t"),
    ("lit_numbers", "literals", "SELECT 1.0, 1e3, 0x41, b'1', TRUE, FALSE FROM t"),
    ("lit_date", "literals", "SELECT DATE '2020-01-01', TIMESTAMP '2020-01-01 00:00:00' FROM t"),
    ("op_ne", "operators", "SELECT id FROM t WHERE a != 1"),
    ("op_ne2", "operators", "SELECT id FROM t WHERE a <> 1"),
    ("op_and_or", "operators", "SELECT id FROM t WHERE a = 1 AND b = 'x' OR a = 2"),
    ("op_and_or_paren", "operators", "SELECT id FROM t WHERE (a = 1 AND b = 'x') OR (a = 2)"),
    ("op_and_chain", "operators", "SELECT id FROM t WHERE a = 1 AND a = 2 AND a = 3"),
    ("op_and_nested", "operators", "SELECT id FROM t WHERE a = 1 AND (a = 2 AND a = 3)"),
    ("op_symbols", "operators", "SELECT id FROM t WHERE a = 1 && a = 2 || NOT a = 3"),
    ("op_not", "operators", "SELECT id FROM t WHERE NOT (a = 1)"),
    ("op_bang", "operators", "SELECT id FROM t WHERE !(a = 1)"),
    ("op_in", "operators", "SELECT id FROM t WHERE a IN (1, 2)"),
    ("op_not_in", "operators", "SELECT id FROM t WHERE a NOT IN (1, 2)"),
    ("op_between", "operators", "SELECT id FROM t WHERE a BETWEEN 1 AND 2"),
    ("op_like", "operators", "SELECT id FROM t WHERE b LIKE 'x%' ESCAPE '!'"),
    ("op_is", "operators", "SELECT id FROM t WHERE a IS NULL OR b IS NOT NULL OR a IS TRUE"),
    ("op_mod_div", "operators", "SELECT a MOD 2, a DIV 2, a % 2 FROM t"),
    ("op_arith_paren", "operators", "SELECT (a + 1) * 2, a + (1 * 2) FROM t"),
    ("op_unary", "operators", "SELECT -a, +a, ~a FROM t"),
    ("op_concat", "operators", "SELECT b || 'x' FROM t"),
    ("op_null_safe", "operators", "SELECT id FROM t WHERE a <=> NULL"),
    ("op_case", "operators",
     "SELECT CASE a WHEN 1 THEN 'one' ELSE 'other' END, CASE WHEN a > 1 THEN 1 END FROM t"),
    # Functions the server renames, reorders or spells its own way
    ("fn_instr", "functions", "SELECT INSTR(b, 'x') FROM t"),
    ("fn_position", "functions", "SELECT POSITION('x' IN b) FROM t"),
    ("fn_locate", "functions", "SELECT LOCATE('x', b) FROM t"),
    ("fn_length", "functions", "SELECT LENGTH(b), CHAR_LENGTH(b), CHARACTER_LENGTH(b) FROM t"),
    ("fn_substring", "functions",
     "SELECT SUBSTRING(b, 2), SUBSTRING(b FROM 2 FOR 3), SUBSTR(b, 2, 3), MID(b, 2, 3) FROM t"),
    ("fn_case", "functions", "SELECT UPPER(b), UCASE(b), LOWER(b), LCASE(b) FROM t"),
    ("fn_now", "functions",
     "SELECT NOW(), CURRENT_TIMESTAMP, CURRENT_TIMESTAMP(), LOCALTIME, LOCALTIMESTAMP(), NOW(3) "
     "FROM t"),
    ("fn_dates", "functions",
     "SELECT CURDATE(), CURRENT_DATE, CURTIME(), CURRENT_TIME, SYSDATE() FROM t"),
    ("fn_users", "functions", "SELECT USER(), CURRENT_USER, CURRENT_USER(), SESSION_USER() FROM t"),
    ("fn_ifnull", "functions", "SELECT IFNULL(a, 0), NVL(a, 0), COALESCE(a, 0) FROM t"),
    ("fn_if", "functions", "SELECT IF(a > 1, 1, 0), NULLIF(a, 1) FROM t"),
    ("fn_cast", "functions",
     "SELECT CAST(a AS CHAR), CAST(b AS SIGNED), CAST(b AS UNSIGNED INTEGER), CAST(a AS DECIMAL(5,2)) "
     "FROM t"),
    ("fn_convert", "functions", "SELECT CONVERT(a, CHAR), CONVERT(b USING latin1) FROM t"),
    ("fn_trim", "functions", "SELECT TRIM(b), TRIM(LEADING 'x' FROM b), LTRIM(b) FROM t"),
    ("fn_concat", "functions", "SELECT CONCAT(b, 'x'), CONCAT_WS(',', b, 'x') FROM t"),
    ("fn_interval", "functions",
     "SELECT d + INTERVAL 1 DAY, DATE_ADD(d, INTERVAL 1 DAY), ADDDATE(d, 1) FROM t"),
    ("fn_extract", "functions", "SELECT EXTRACT(YEAR FROM d), YEAR(d) FROM t"),
    ("fn_json", "functions",
     "SELECT JSON_EXTRACT(c, \"$.k\"), JSON_UNQUOTE(JSON_EXTRACT(c, '$.k')), JSON_VALUE(c, '$.k') "
     "FROM t"),
    ("fn_user_defined", "functions", "SELECT twice(a), mdbls_rewrites.twice(a) FROM t"),
    ("fn_sequence", "functions", "SELECT NEXTVAL(s), NEXT VALUE FOR s, LASTVAL(s) FROM t"),
    ("fn_math", "functions", "SELECT ABS(a), CEIL(e), CEILING(e), POW(a, 2), POWER(a, 2) FROM t"),
    # Aggregates and windows
    ("agg_count", "aggregates", "SELECT COUNT(*), COUNT(1), COUNT(a), COUNT(DISTINCT a) FROM t"),
    ("agg_group", "aggregates", "SELECT a, SUM(e) FROM t GROUP BY a HAVING SUM(e) > 1"),
    ("agg_group_concat", "aggregates",
     "SELECT GROUP_CONCAT(b ORDER BY b DESC SEPARATOR ';') FROM t"),
    ("window", "aggregates",
     "SELECT ROW_NUMBER() OVER (ORDER BY id), SUM(a) OVER (PARTITION BY b) FROM t"),
    ("window_named", "aggregates", "SELECT SUM(a) OVER w FROM t WINDOW w AS (ORDER BY id)"),
    # Joins
    ("join_inner", "joins", "SELECT t.id FROM t JOIN u ON u.t_id = t.id"),
    ("join_inner_kw", "joins", "SELECT t.id FROM t INNER JOIN u ON u.t_id = t.id"),
    ("join_comma", "joins", "SELECT t.id FROM t, u WHERE u.t_id = t.id"),
    ("join_cross", "joins", "SELECT t.id FROM t CROSS JOIN u"),
    ("join_left", "joins", "SELECT t.id FROM t LEFT JOIN u ON u.t_id = t.id"),
    ("join_left_outer", "joins", "SELECT t.id FROM t LEFT OUTER JOIN u ON u.t_id = t.id"),
    ("join_right", "joins", "SELECT t.id FROM u RIGHT JOIN t ON u.t_id = t.id"),
    ("join_using", "joins", "SELECT id FROM t JOIN w USING (id)"),
    ("join_natural", "joins", "SELECT id FROM t NATURAL JOIN w"),
    ("join_three", "joins",
     "SELECT t.id FROM t JOIN u ON u.t_id = t.id JOIN w ON w.id = u.y"),
    ("join_nested", "joins",
     "SELECT t.id FROM t JOIN (u JOIN w ON w.id = u.y) ON u.t_id = t.id"),
    ("join_straight", "joins", "SELECT t.id FROM t STRAIGHT_JOIN u ON u.t_id = t.id"),
    # Subqueries, CTEs, set operations
    ("sub_scalar", "subqueries", "SELECT id, (SELECT MAX(y) FROM u) AS m FROM t"),
    ("sub_in", "subqueries", "SELECT id FROM t WHERE id IN (SELECT t_id FROM u)"),
    ("sub_exists", "subqueries",
     "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)"),
    ("sub_correlated", "subqueries",
     "SELECT id, (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) AS n FROM t"),
    ("sub_derived", "subqueries", "SELECT d.id FROM (SELECT id FROM t) AS d"),
    ("cte", "subqueries", "WITH c AS (SELECT id FROM t) SELECT id FROM c"),
    ("cte_columns", "subqueries", "WITH c (k) AS (SELECT id FROM t) SELECT k FROM c"),
    ("cte_recursive", "subqueries",
     "WITH RECURSIVE r (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 3) SELECT n FROM r"),
    ("union", "subqueries", "SELECT id FROM t UNION SELECT id FROM w"),
    ("union_all", "subqueries", "SELECT id FROM t UNION ALL SELECT id FROM w"),
    ("except", "subqueries", "SELECT id FROM t EXCEPT SELECT id FROM w"),
    ("values", "subqueries", "VALUES (1, 2), (3, 4)"),
    # Clauses
    ("order_limit", "clauses", "SELECT id FROM t ORDER BY a DESC, id LIMIT 10"),
    ("limit_offset", "clauses", "SELECT id FROM t LIMIT 5 OFFSET 2"),
    ("limit_comma", "clauses", "SELECT id FROM t LIMIT 2, 5"),
    ("distinct", "clauses", "SELECT DISTINCT a FROM t"),
    ("no_from", "clauses", "SELECT 1 AS one"),
    ("dual", "clauses", "SELECT 1 AS one FROM DUAL"),
    ("check_option", "clauses", "SELECT id, a FROM t WHERE a > 0 WITH CHECK OPTION"),
    ("check_option_local", "clauses", "SELECT id, a FROM t WHERE a > 0 WITH LOCAL CHECK OPTION"),
    # Changes: each differs from another case's server form
    ("chg_col", "changes", "SELECT a FROM t"),
    ("chg_where", "changes", "SELECT id FROM t WHERE a <> 2"),
    ("chg_join", "changes", "SELECT t.id FROM t LEFT JOIN u ON u.t_id = t.a"),
    ("chg_alias", "changes", "SELECT id AS j FROM t"),
    ("chg_order", "changes", "SELECT id FROM t ORDER BY a, id LIMIT 10"),
    ("chg_paren", "changes", "SELECT id FROM t WHERE a = 1 AND (b = 'x' OR a = 2)"),
    ("chg_instr", "changes", "SELECT INSTR('x', b) FROM t"),
]

# View cases written with a column list: CREATE VIEW v_<id> (<list>) AS ...
VIEW_COLUMN_LISTS = {"view_columns": "k, l"}

# Pairs whose server forms must give different keys
VIEW_DIFFERS = {
    "chg_col": ["col"],
    "chg_where": ["op_ne"],
    "chg_join": ["join_left"],
    "chg_alias": ["col_alias"],
    "chg_order": ["order_limit"],
    "chg_paren": ["op_and_or"],
    "chg_instr": ["fn_instr"],
}

# (id, group, column definitions and table constraints) for tables:
# CREATE TABLE x_<id> (<definitions>)
TABLES = [
    ("chk_simple", "checks", "a INT, CHECK (a > 0)"),
    ("chk_named", "checks", "a INT, CONSTRAINT c1 CHECK (a > 0)"),
    ("chk_column", "checks", "a INT CHECK (a > 0)"),
    ("chk_paren", "checks", "a INT, b INT, CHECK ((a > 0) AND (b > 0))"),
    ("chk_or", "checks", "a INT, b INT, CHECK (a > 0 OR b IS NULL OR b = 1)"),
    ("chk_instr", "checks", "n VARCHAR(20), CHECK (INSTR(n, '@') = 0)"),
    ("chk_length", "checks", "n VARCHAR(20), CHECK (LENGTH(n) > 1)"),
    ("chk_char_length", "checks", "n VARCHAR(20), CHECK (CHAR_LENGTH(n) > 1)"),
    ("chk_in", "checks", "e ENUM('a','B'), CHECK (e IN ('a', 'B'))"),
    ("chk_json", "checks",
     "j LONGTEXT, CHECK (JSON_EXTRACT(j, \"$.in\") IS NULL OR JSON_EXTRACT(j, '$.in') >= 1)"),
    ("chk_json_valid", "checks", "j JSON"),
    ("chk_json_schema", "checks",
     "j JSON, CHECK (JSON_SCHEMA_VALID('{ \"type\": \"object\" }', j))"),
    ("chk_regexp", "checks", "n VARCHAR(20), CHECK (n REGEXP '^[a-z]+$')"),
    ("chk_ne", "checks", "a INT, CHECK (a != 5)"),
    ("chk_between", "checks", "a INT, CHECK (a BETWEEN 1 AND 10)"),
    ("chk_case", "checks", "a INT, CHECK (CASE WHEN a > 1 THEN 1 ELSE 0 END = 1)"),
    ("gen_plus", "generated", "a INT, g INT AS (a + 1)"),
    ("gen_stored", "generated", "a INT, g INT AS (a + 1) STORED"),
    ("gen_always", "generated", "a INT, g INT GENERATED ALWAYS AS (a * 2) VIRTUAL"),
    ("gen_length", "generated", "b BLOB, g INT AS (LENGTH(b))"),
    ("gen_concat", "generated", "a VARCHAR(5), b VARCHAR(5), g VARCHAR(20) AS (CONCAT(a, '-', b))"),
    ("gen_json", "generated", "j JSON, g VARCHAR(20) AS (JSON_UNQUOTE(JSON_EXTRACT(j, '$.k')))"),
    ("gen_if", "generated", "a INT, g INT AS (IF(a > 0, a, NULL))"),
    ("gen_date", "generated", "d DATETIME, g DATE AS (CAST(d AS DATE))"),
    ("def_literal", "defaults", "a INT DEFAULT 5, b VARCHAR(5) DEFAULT 'x', c DOUBLE DEFAULT 1.0"),
    ("def_expr", "defaults", "a INT DEFAULT (1 + 1), u UUID DEFAULT (UUID())"),
    ("def_now", "defaults",
     "a DATETIME DEFAULT NOW(), b TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3) "
     "ON UPDATE CURRENT_TIMESTAMP(3)"),
    ("def_bit", "defaults", "a BIT(1) DEFAULT 0, b BIT(3) DEFAULT b'101', c BOOLEAN DEFAULT TRUE"),
    ("def_string_expr", "defaults", "a VARCHAR(40) DEFAULT (CONCAT('a', 'b'))"),
    ("def_sequence", "defaults", "a INT DEFAULT (NEXTVAL(s))"),
    ("part_hash", "partitioning", "id INT PRIMARY KEY) PARTITION BY HASH (id) PARTITIONS 2 -- "),
    ("part_range", "partitioning",
     "id INT PRIMARY KEY) PARTITION BY RANGE (id) "
     "(PARTITION p0 VALUES LESS THAN (10), PARTITION p1 VALUES LESS THAN MAXVALUE) -- "),
    ("part_expr", "partitioning",
     "id INT, d DATE, PRIMARY KEY (id, d)) PARTITION BY RANGE (YEAR(d)) "
     "(PARTITION p0 VALUES LESS THAN (2020), PARTITION p1 VALUES LESS THAN MAXVALUE) -- "),
    ("part_hash_default", "partitioning", "id INT) PARTITION BY HASH (id) -- "),
    ("part_hash_one", "partitioning", "id INT) PARTITION BY HASH (id) PARTITIONS 1 -- "),
    ("part_hash_named", "partitioning",
     "id INT) PARTITION BY HASH (id) (PARTITION a, PARTITION B) -- "),
    ("part_hash_count_named", "partitioning",
     "id INT) PARTITION BY HASH (id) PARTITIONS 2 (PARTITION a, PARTITION b) -- "),
    ("part_hash_mod", "partitioning", "a INT) PARTITION BY HASH (MOD(a, 7)) PARTITIONS 2 -- "),
    ("part_linear_hash", "partitioning",
     "id INT) PARTITION BY LINEAR HASH (id + 1) PARTITIONS 3 -- "),
    ("part_key_primary", "partitioning", "id INT PRIMARY KEY) PARTITION BY KEY () PARTITIONS 2 -- "),
    ("part_key_columns", "partitioning",
     "a INT, b INT) PARTITION BY KEY (A, b) PARTITIONS 2 -- "),
    ("part_key_algorithm_1", "partitioning",
     "a INT) PARTITION BY LINEAR KEY ALGORITHM = 1 (a) PARTITIONS 2 -- "),
    ("part_key_algorithm_2", "partitioning",
     "a INT) PARTITION BY KEY ALGORITHM = 2 (a) PARTITIONS 2 -- "),
    ("part_key_algorithm_name", "partitioning",
     "a INT) PARTITION BY KEY ALGORITHM = crc32c (a) PARTITIONS 2 -- "),
    ("part_range_values", "partitioning",
     "a INT) PARTITION BY RANGE (a) (PARTITION p0 VALUES LESS THAN (-5), "
     "PARTITION p1 VALUES LESS THAN (5 + 6), PARTITION p2 VALUES LESS THAN (0012)) -- "),
    ("part_range_to_days", "partitioning",
     "d DATE) PARTITION BY RANGE (TO_DAYS(d)) "
     "(PARTITION p0 VALUES LESS THAN (TO_DAYS('2020-01-01')), "
     "PARTITION p1 VALUES LESS THAN (TO_DAYS('2021-03-15 10:00:00')), "
     "PARTITION p2 VALUES LESS THAN (YEAR('2024-02-02') * 1000), "
     "PARTITION p3 VALUES LESS THAN MAXVALUE) -- "),
    ("part_list", "partitioning",
     "a INT) PARTITION BY LIST (a) (PARTITION p0 VALUES IN (3, 1, NULL), "
     "PARTITION p1 VALUES IN (2), PARTITION pd DEFAULT) -- "),
    ("part_range_columns", "partitioning",
     "a INT, b VARCHAR(10), d DATE) PARTITION BY RANGE COLUMNS (a, b, d) "
     "(PARTITION p0 VALUES LESS THAN (10, 'x', '2020-01-01'), "
     "PARTITION p1 VALUES LESS THAN (20, 'y', '2021-1-1'), "
     "PARTITION p2 VALUES LESS THAN (MAXVALUE, MAXVALUE, MAXVALUE)) -- "),
    ("part_list_columns", "partitioning",
     "a INT, b CHAR(2)) PARTITION BY LIST COLUMNS (a, b) "
     "(PARTITION p0 VALUES IN ((1, 'a'), (2, 'b')), PARTITION p1 VALUES IN ((NULL, 'c'))) -- "),
    ("part_list_columns_one", "partitioning",
     "b VARCHAR(5)) PARTITION BY LIST COLUMNS (b) "
     "(PARTITION p0 VALUES IN ('a', 'b'), PARTITION p1 VALUES IN ('c', NULL)) -- "),
    ("part_options", "partitioning",
     "a INT) PARTITION BY RANGE (a) (PARTITION p0 VALUES LESS THAN (10) COMMENT = 'low' "
     "MAX_ROWS = 100 STORAGE ENGINE = InnoDB, PARTITION p1 VALUES LESS THAN MAXVALUE "
     "ENGINE InnoDB COMMENT 'it''s high' MIN_ROWS 5) -- "),
    ("part_sub_hash", "partitioning",
     "a INT, d DATE) PARTITION BY RANGE (YEAR(d)) SUBPARTITION BY HASH (TO_DAYS(d)) "
     "SUBPARTITIONS 2 (PARTITION p0 VALUES LESS THAN (2020), "
     "PARTITION p1 VALUES LESS THAN MAXVALUE) -- "),
    ("part_sub_named", "partitioning",
     "a INT, d DATE) PARTITION BY RANGE (YEAR(d)) SUBPARTITION BY HASH (TO_DAYS(d)) "
     "(PARTITION p0 VALUES LESS THAN (2020) (SUBPARTITION s0, SUBPARTITION s1), "
     "PARTITION p1 VALUES LESS THAN MAXVALUE (SUBPARTITION s2 COMMENT 'x', SUBPARTITION s3)) -- "),
    ("part_sub_key", "partitioning",
     "a INT, b INT) PARTITION BY LIST (a) SUBPARTITION BY LINEAR KEY (b) SUBPARTITIONS 2 "
     "(PARTITION p0 VALUES IN (1, 2), PARTITION p1 VALUES IN (3)) -- "),
    ("part_system_time", "partitioning",
     "a INT) WITH SYSTEM VERSIONING PARTITION BY SYSTEM_TIME -- "),
    ("part_system_time_limit", "partitioning",
     "a INT) WITH SYSTEM VERSIONING PARTITION BY SYSTEM_TIME LIMIT 1000 "
     "(PARTITION p0 HISTORY, PARTITION pn CURRENT) -- "),
    ("part_system_time_interval", "partitioning",
     "a INT) WITH SYSTEM VERSIONING PARTITION BY SYSTEM_TIME INTERVAL 1 WEEK "
     "STARTS '2020-01-01 00:00:00' PARTITIONS 3 -- "),
    ("part_system_time_auto", "partitioning",
     "a INT) WITH SYSTEM VERSIONING PARTITION BY SYSTEM_TIME INTERVAL 1 QUARTER "
     "STARTS TIMESTAMP'2020-01-01 00:00:00' AUTO -- "),
    ("chg_part_count", "changes", "id INT) PARTITION BY HASH (id) PARTITIONS 3 -- "),
    ("chg_part_linear", "changes", "id INT) PARTITION BY LINEAR HASH (id) PARTITIONS 2 -- "),
    ("chg_part_bound", "changes",
     "id INT) PARTITION BY RANGE (id) "
     "(PARTITION p0 VALUES LESS THAN (11), PARTITION p1 VALUES LESS THAN MAXVALUE) -- "),
    ("chg_part_name", "changes",
     "id INT) PARTITION BY RANGE (id) "
     "(PARTITION q0 VALUES LESS THAN (10), PARTITION p1 VALUES LESS THAN MAXVALUE) -- "),
    ("chg_part_list", "changes",
     "a INT) PARTITION BY LIST (a) (PARTITION p0 VALUES IN (3, 1), "
     "PARTITION p1 VALUES IN (2, NULL), PARTITION pd DEFAULT) -- "),
    ("chg_part_key", "changes", "a INT, b INT) PARTITION BY KEY (b, a) PARTITIONS 2 -- "),
    ("chg_part_comment", "changes",
     "a INT) PARTITION BY RANGE (a) (PARTITION p0 VALUES LESS THAN (10) COMMENT = 'Low' "
     "MAX_ROWS = 100, PARTITION p1 VALUES LESS THAN MAXVALUE COMMENT 'it''s high' "
     "MIN_ROWS 5) -- "),
    ("chg_chk", "changes", "a INT, CHECK (a >= 0)"),
    ("chg_gen", "changes", "a INT, g INT AS (a + 2)"),
    ("chg_def", "changes", "a INT DEFAULT (1 + 2), u UUID DEFAULT (UUID())"),
]

TABLE_DIFFERS = {
    "chg_chk": ["chk_simple"],
    "chg_gen": ["gen_plus"],
    "chg_def": ["def_expr"],
    "chg_part_count": ["part_hash"],
    "chg_part_linear": ["part_hash"],
    "chg_part_bound": ["part_range"],
    "chg_part_name": ["part_range"],
    "chg_part_list": ["part_list"],
    "chg_part_key": ["part_key_columns"],
    "chg_part_comment": ["part_options"],
}

_DEFINER = re.compile(
    r"\s+DEFINER\s*=\s*(?:`(?:[^`]|``)*`|'(?:[^'\\]|\\.)*'|[\w.$-]+)"
    r"(?:\s*@\s*(?:`(?:[^`]|``)*`|'(?:[^'\\]|\\.)*'|[\w.%$-]+))?",
    re.IGNORECASE,
)


class Client:
    """The mariadb command-line client, run once per call with --xml."""

    def __init__(self, defaults_file: str, client: str, database: str):
        self.base = [client, f"--defaults-extra-file={defaults_file}", "--xml",
                     "--default-character-set=utf8mb4"]
        self.database = database

    def run(self, sql: str, database: bool = True) -> list:
        """The result sets of a script, each a list of rows (dicts).

        Raises:
            RuntimeError: With the client's message, where a statement fails.
        """
        command = self.base + ([f"--database={self.database}"] if database else [])
        answer = subprocess.run(command, input=sql, capture_output=True, text=True,
                                encoding="utf-8")
        if answer.returncode != 0:
            # The client echoes the failed statement between dashed lines before its message
            raise RuntimeError(answer.stderr.strip().split("\n")[-1])
        results = []
        text = answer.stdout.strip()
        # One XML document per result set
        for document in re.findall(r"<\?xml.*?</resultset>", text, re.DOTALL):
            root = ET.fromstring(document.split("?>", 1)[1])
            results.append([
                {field.get("name"): (None if field.get("{http://www.w3.org/2001/XMLSchema-instance}nil")
                                     == "true" else (field.text or ""))
                 for field in row.findall("field")}
                for row in root.findall("row")
            ])
        return results


def _shown(rows: list, column: str) -> str:
    statement = rows[0][column]
    return _DEFINER.sub("", statement, count=1)


def _view_statement(case_id: str, select: str) -> str:
    columns = VIEW_COLUMN_LISTS.get(case_id)
    listed = f" ({columns})" if columns else ""
    return f"CREATE VIEW v_{case_id}{listed} AS {select}"


def _table_statement(case_id: str, definitions: str) -> str:
    # A partitioning case closes the parenthesis itself and comments the one added here out
    if definitions.endswith(" -- "):
        return f"CREATE TABLE x_{case_id} ({definitions[:-4]}"
    return f"CREATE TABLE x_{case_id} ({definitions})"


def cases() -> list:
    found = []
    for case_id, group, select in VIEWS:
        found.append({"id": case_id, "kind": "view", "group": group,
                      "written": _view_statement(case_id, select),
                      "differs": VIEW_DIFFERS.get(case_id, [])})
    for case_id, group, definitions in TABLES:
        found.append({"id": case_id, "kind": "table", "group": group,
                      "written": _table_statement(case_id, definitions),
                      "differs": TABLE_DIFFERS.get(case_id, [])})
    return found


def collect(client: Client, found: list) -> str:
    """Runs every case; fills in `server` (and `error`). Returns the server's version."""
    exists = client.run(
        f"SELECT COUNT(*) AS n FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = "
        f"'{client.database}'", database=False)
    if exists[0][0]["n"] != "0":
        sys.exit(f"The database `{client.database}` exists; this script creates and drops its own.")
    version = client.run("SELECT VERSION() AS v", database=False)[0][0]["v"]
    client.run(f"CREATE DATABASE `{client.database}` CHARACTER SET utf8mb4", database=False)
    try:
        client.run("DELIMITER %%\n" + SETUP.replace(";\n", "%%\n") + "DELIMITER ;\n")
        for case in found:
            show = ("SHOW CREATE VIEW v_" if case["kind"] == "view" else "SHOW CREATE TABLE x_")
            try:
                results = client.run(f"{case['written']};\n{show}{case['id']};\n")
                column = "Create View" if case["kind"] == "view" else "Create Table"
                case["server"] = _shown(results[-1], column)
            except RuntimeError as e:
                case["server"] = None
                case["error"] = str(e)
                print(f"refused: {case['id']}: {e}", file=sys.stderr)
    finally:
        client.run(f"DROP DATABASE IF EXISTS `{client.database}`", database=False)
    return version


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--defaults-file", help="the option file with the connection options")
    parser.add_argument("--client", default="mariadb", help="the mariadb client to run")
    parser.add_argument("--database", default="mdbls_rewrites")
    parser.add_argument("--cases-only", action="store_true",
                        help="write the cases without a server, to review them")
    args = parser.parse_args()

    found = cases()
    if args.cases_only:
        version = None
        name = "cases.json"
    else:
        if not args.defaults_file:
            sys.exit("Give --defaults-file: the connection options are read from it.")
        client = Client(os.path.expanduser(args.defaults_file), args.client, args.database)
        version = collect(client, found)
        major_minor = ".".join(version.split("-")[0].split(".")[:2])
        name = f"mariadb-{major_minor}.json"
    document = {
        "about": "What a MariaDB server stores for a view or a table, next to what was written: "
                 "each case ran after `setup` in a database created with CHARACTER SET utf8mb4, "
                 "sql_mode the server default; `server` is SHOW CREATE VIEW / SHOW CREATE TABLE "
                 "without its DEFINER, null where the server refused the statement. The canonical "
                 "keys of `written` and `server` must be equal (or both null), and differ from "
                 "those of each case named in `differs` (docs/plans/canonical-keys.md). Written "
                 "by scripts/collect_rewrite_fixtures.py.",
        "server": version,
        "database": args.database,
        "setup": SETUP,
        "cases": found,
    }
    os.makedirs(OUT_DIR, exist_ok=True)
    path = os.path.normpath(os.path.join(OUT_DIR, name))
    with open(path, "w", encoding="utf-8") as f:
        json.dump(document, f, indent=1, ensure_ascii=False)
        f.write("\n")
    refused = sum(1 for case in found if case.get("server") is None) if version else 0
    print(f"{path}: {len(found)} cases" + (f", {refused} refused" if version else ""))


if __name__ == "__main__":
    main()
