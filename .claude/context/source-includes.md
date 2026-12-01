# SOURCE includes (P9)

Part of the project context; the index is [../PROJECT_CONTEXT.md](../PROJECT_CONTEXT.md).

## Decisions on SOURCE includes (the user, 2026-10-19)

- **MSM `SOURCE '<path>'[<start>:<end>];` is read as msm_plugin's `prepare_release` expands it**, a text preprocessor, one level deep. The outline of a script holds the included files' objects, folded in its context.
- **No slice = the whole file, and slices take line numbers `lnN`** (1-based, the end line included, `ln-1` the last). msm left a slice-less directive unexpanded; the user called that a bug. Fixed in mariadb-shell-plugins PR #60, which also made msm's pattern match the server's scan: the path stays on the directive's line, and white space is ASCII (`re.ASCII`). The skill text for it is ai-plugins PR #61, to merge after #60.
- **A selected part without a final line break keeps the directive's line break after it** (msm's rule too, mariadb-shell-plugins#157; `expand_sources`): so a statement or banner right after the directive starts its own line. Not for an empty part or a directive on the script's last line without one. A lone `\r` is a line break on both sides (msm reads in text mode): a part ending with one adds none, a directive line ending with one keeps it. In the segments the break is the script's, at its own offset; a CRLF script keeps its own `\r\n` (msm sees `\n`; same lines).
- **The client's `source file` / `\. file` is not supported.**
- **Outline view:** keep the schema → object tree; an included object names its file in `detail`.
- **A file both included and listed in `catalogFiles` is folded only through the include.**
- **`db.execute_sql_script` (mcp_plugin) should expand SOURCE too:** the user handed that to a shell-plugins session. The prompt asked for an optional `source_dir` argument for inline scripts, the allowed-path check on every included file, refusals before anything runs, and one shared implementation with msm.

## Current state

- **SOURCE includes (P9, `source_include.cc`, plan `docs/plans/source-includes.md`):**
  - **Checks:** a statement that is a directive gets `Check_status::source_directive` and is not parsed. A statement with directive lines in it is parsed with them blanked, which keeps the per-statement checks a function of the document's text. `find_source_directives(text, from, to)` keeps that linear.
  - **Outline:** `build_outline(Source_expansion, ...)` folds the expanded text with a placeholder source (`UINT32_MAX`), then maps those origins back through `Catalog::for_each_origin`; `Origin::source` k means `Outline::includes[k - 1]`. Notes on included text move to the directive and name `file:line`.
  - **Workspace catalog:** included files become `files` entries; a listed file another listed file includes is skipped.
  - **Server:** `outline_of` expands, reading through `include_reader()` (the `Include_texts` table of open documents that some document includes, else disk), and posts `on_outline_includes` (includes + `source_problems`) to the loop. `sync_include_texts` keeps that table and marks includers' outlines stale (`Outline_cache::epoch`). `schedule_include_scan` folds after every check pass when the text has directives. The `source` diagnostics come from there.
  - **LSP:** `documentLink` on paths; a `**/*.sql` watcher registered when the client allows dynamic registration; document symbols put included objects on their directive (`Symbols::local`); definition and workspace symbols go into the included file; references and rename cover the included files (below).
  - **JSON and CLI:** outline JSON has `includes` and `source`. CLI `check`/`outline` expand; `--no-source` turns that off.
  - **Navigation and context (2026-10-19):**
    - Hover names the defining file.
    - In a SOURCE path, completion lists folders and `.sql` files; `/` is a trigger, answering an empty list outside SOURCE paths.
    - References and rename search `Outline::expanded` (the expanded text and its index, kept by `build_outline`) and map hits back per file. They need a fresh outline, so references use one too.
    - From an included file, they run in the open script that includes it (`Ref_scope`, `Including_script`; `Open_document::includer_uri`): the position moves into the script's expanded text when the include's text equals the file's current text, else the file is searched alone.
    - An open file that an open script includes takes the script's state where it is included (`Source_context`: schema, `sql_mode`, delimiter; `apply_include_contexts`), below anything the client set. `Outline_options::schema` (from that, or from `currentSchema`) is the outline's initial schema.
    - `schema_in_use` skips comments after `USE`: MSM writes `USE /*<msm:schema_prefix>*/x/*<msm:schema_postfix>*/`, and so does the fixture.
  - **Measured:** on MariaDB Shell's REST project `mariadb_rest_service_next.sql`, 168 objects, no diagnostics, 35 ms for the first `documentSymbol`.

## Gotchas

- **An included file's statement and its leading comments can be in different files** (comments above a `source` line, the include starting with the statement): the fold works on the expanded text, so compare `source` before writing a range "in its file" (`Json_outline::rest_statements`).
