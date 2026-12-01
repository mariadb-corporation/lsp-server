# Origin

Copied from mariadb-shell-plugins, `msm_plugin/tests/fixtures/sections/`, at commit
9918e5f3 (mariadb-corporation/mariadb-shell-plugins#156, branch `msm/section-banners-grammar`,
PR A of `msm_plugin/docs/plans/section-banners.md`). `README.md` is theirs, unchanged. A change goes
into msm first and is copied from there; do not edit these files here.

`Sections.shared_fixtures` (`unittest/mariadblanguageserver/sections_t.cc`) runs every case:
`tokenizer.sections` where present, else `sections`, against the outline's `sections`, and a
`duplicate-section` note exactly where `error` is `duplicate-section` (`descending-section` is
not checked: the order of ids is not the server's business).
