# MariaDB LSP Server

The MariaDB LSP Server provides code editors and agentic coding tools with high-performance SQL language services. It is part of MariaDB Shell and the MariaDB AI Plugins project.

The implementation plan is in [docs/plans/core-implementation.md](docs/plans/core-implementation.md).

## Building

The build follows MariaDB Shell's. It needs CMake 3.22 or newer, Ninja, bison 3.7.4 or newer (Homebrew bison on macOS), git, and a C++23 compiler (on Windows, Visual Studio 2022 17.13 or newer: the build uses `/std:c++23preview`).

```bash
cmake -S . -B bld -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build bld
ctest --test-dir bld
```

- The configure step fetches vcpkg into `../vcpkg`, or uses `VCPKG_ROOT`, and installs the dependencies in `vcpkg.json` for the host's triplet (`arm64-osx`, `x64-linux`, `x64-windows`, ...). `-DWITH_VCPKG_TRIPLET=<triplet>` picks another one (for example `x64-linux-dynamic`), `-DWITH_VCPKG_TRIPLET=OFF` uses the system's packages instead, and an explicit `-DCMAKE_TOOLCHAIN_FILE` is respected. Each configure moves that checkout to the `builtin-baseline` in `vcpkg.json` (fetching it if needed) and re-bootstraps vcpkg when its tool release changed; it stops instead if the checkout has local changes, `-DVCPKG_GIT_TAG=<ref>` pins another ref and `-DVCPKG_FOLLOW_REF=OFF` leaves the checkout as it is. `-DWITH_TESTS=0` leaves GoogleTest out.
- The MariaDB client library is built from a MariaDB server tree, as in MariaDB Shell. Without options the configure step fetches the server at the commit `libs/mariadbparser` is pinned to into `../mariadb-server-lsp` and builds only the client targets there. To use an existing server build instead, pass `-DMARIADB_SOURCE_DIR=<src> -DMARIADB_BUILD_DIR=<bld>`, with `mariadbclient mysys mysys_ssl caching_sha2_password GenError` built in it; a tree that is not at the pin gets a warning, which `-DMDBLS_CHECK_SERVER_PIN=OFF` turns off. `-DWITH_MARIADB_CLIENT=OFF` builds without the client library.
- `-DWITH_ASAN=ON` and `-DWITH_UBSAN=ON` build with AddressSanitizer (leaks reported too, on macOS as well) and UndefinedBehaviorSanitizer; `-DWITH_FUZZERS=ON` (clang) builds both in and adds the libFuzzer targets of `fuzz/`, run by ctest. See [Tests](docs/language-server.md#tests).

## Packaging

`cmake --build bld --target package` (or `cpack` in the build directory) makes a zip of
`bin/mariadb-lsp`, `LICENSE`, `README.md` and `docs/`, named as MariaDB Shell's packages are:
`mariadb-lsp-<version>-<platform>.zip`. The platform is, for example, `macos26-arm-64bit`,
`linux-glibc2.41-arm-64bit` or `windows-x86-64bit`, and `-DMDBLS_PLATFORM=` overrides it.
A Debug build's zip ends in `-debug`. With a static vcpkg triplet (`arm64-osx`,
`x64-linux`) the binary links only system libraries, so it runs wherever it is copied, for
example to `~/.local/bin`, where the VS Code extension looks. With a `-dynamic` triplet, and
the Windows ones, OpenSSL and zlib are shared libraries: the package holds them in `lib/`
(on Windows beside the binary in `bin/`), where the installed binary finds them, so it runs
from the unpacked package. `cmake --install bld --prefix <dir>` installs the same files.

## In MariaDB Shell

This repository makes no releases of its own: MariaDB Shell builds it as its
`src/lsp-server` submodule and installs `mariadb-lsp` next to `mariadb-shell` in its
packages, where mariadb-shell-plugins' MCP server finds it for its `sql` tools. The shell
passes its vcpkg toolchain and triplet, its MariaDB server tree
(`-DMDBLS_CHECK_SERVER_PIN=OFF`) and `-DWITH_TESTS=0`, and the binary uses the OpenSSL and
zlib the shell ships. So `vcpkg.json` keeps the shell's `builtin-baseline` and its
`openssl` and `zlib` versions, which the shell's configure step checks. The tests run here,
in this repository's CI.

## Command line

```bash
mariadb-lsp lsp                   # the language server, LSP over stdin and stdout
mariadb-lsp check FILE...         # syntax errors as FILE:LINE:COL, exit 1 if any
mariadb-lsp check --format json FILE...
mariadb-lsp outline FILE          # the schema objects the file defines, as JSON
                                  # (check and outline expand MSM SOURCE directives;
                                  # --no-source reads them as SQL; --source-dir DIR
                                  # takes relative paths from DIR, e.g. for stdin)
mariadb-lsp edit --edits R.json --source-dir DIR -
                                  # schema edits (renames; add, change, drop tables, columns,
                                  # keys, views, routines) applied to an MSM script and its
                                  # includes: text edits, migration DDL, new outline as JSON
                                  # (docs/edit-format.md); writes no file
mariadb-lsp edit --fold R.json    # a migration's statements folded into the fewest that
                                  # do the same (an ADD COLUMN takes a later MODIFY), as
                                  # JSON (docs/edit-format.md)
mariadb-lsp describe FILE         # what each statement does, as JSON: verb, kind, flags,
                                  # the objects it names, REST service and schema
                                  # (docs/describe-format.md)
mariadb-lsp describe --statements LIST.json
                                  # the same for a JSON array of statements, one per item
mariadb-lsp canonical -           # canonical keys of view queries, expressions and
                                  # PARTITION BY clauses, the server's own rewrites
                                  # folded, as JSON
                                  # (docs/canonical-format.md)
mariadb-lsp format FILE           # the file with its queries laid out, to stdout
mariadb-lsp format --line-width 100 --keyword-case lower FILE
mariadb-lsp split FILE            # the statements: position, kind, delimiter, sql_mode
mariadb-lsp split --format json --text FILE
mariadb-lsp tokens FILE           # the tokens of every statement
mariadb-lsp tree FILE             # the parse tree of every statement
mariadb-lsp complete --at 12:8 FILE   # the completion candidates at line 12, column 8
mariadb-lsp connections           # the connections MariaDB Shell's secret store holds
mariadb-lsp --version             # "mariadb-lsp 26.12.1"
mariadb-lsp check --connection app@db.example.com/shop FILE
                                  # with the server's sql_mode, version and catalog:
                                  # unknown tables and columns are warnings
```

The language server's capabilities, options and MariaDB-specific messages are described in [docs/language-server.md](docs/language-server.md).

`--sql-mode`, `--delimiter` and `--version-id` set the state at the start of the file; `SET sql_mode` and `DELIMITER` in the file are followed from there. `--connection URI` reads them from a server instead, unless given; the password comes from MariaDB Shell's secret store, found next to `mariadb-shell` on `PATH` or in `--shell-bin-dir`, or with `-p` is asked for on the terminal; a URI holding a password is refused. `mariadb-lsp --help` lists all options.

Files are read as UTF-8. A Latin-1 file is converted to UTF-8 first when `--charset latin1` is given, or when it declares `SET NAMES latin1` (also in a versioned comment, as mysqldump writes it) before its first byte that is not UTF-8. Line and column numbers stay those of the original file. Any other file that is not valid UTF-8 is an error naming the first such byte, with exit status 2.

## Layout

| Path | What it is |
| --- | --- |
| `libs/mariadbparser/` | the MariaDB server grammar and lexer as a standalone C library ([README](libs/mariadbparser/README.md)) |
| `libs/sqlsplitter/` | MariaDB Shell's SQL statement splitter, maintained by hand ([UPSTREAM.md](libs/sqlsplitter/UPSTREAM.md)) |
| `libs/mariadblanguageserver/` | the language server engine (statement index, line map, sql_mode tracking, parser pool, syntax check, parse trees, schema catalog, outline, documents, semantic tokens, name analysis, completion, navigation, workspace and live catalogs, connection URIs, the shell's secret store) and the LSP server (`src/lsp/`) |
| `src/mariadb-lsp/` | the `mariadb-lsp` command: `lsp`, `check`, `outline`, `split`, `tokens`, `tree`, `complete`, `connections` |
| `tests/fixtures/sql/` | SQL files used by tests (sakila schema, world, a mysqldump file) |
| `scripts/gen_fixture_dump.py` | writes a mysqldump-style file of a given size for benchmarks |
| `scripts/gen_builtin_functions.py` | writes the built-in function table (names, call forms, summaries) from a MariaDB server tree; run by hand, output committed |
| `unittest/` | GoogleTest suites, built into one `run_unit_tests` binary |
| `tests/e2e/` | end-to-end tests of the language server, in Python |
| `fuzz/` | libFuzzer targets: the splitter, the edit path, the parser and the formatter |
| `cmake/` | build modules, most copied from MariaDB Shell |
| `docs/plans/` | the implementation plan |
| `docs/outline-format.md` | the outline JSON format |
| `docs/language-server.md` | the language server: capabilities, options, MariaDB messages |

Contributing information can be found in the [CONTRIBUTING.md](CONTRIBUTING.md) file.

## License

This project is part of the MariaDB Shell project and is therefore licensed under
**GPL-2.0** — see [LICENSE](LICENSE)
