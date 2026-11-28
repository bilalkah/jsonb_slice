# Read selected JSONB data with TOAST slices

<span class="release-mark">0.6.0 · one TOAST scan per lookup</span>

`jsonb_slice` is a PostgreSQL extension experiment. It can read an
object key, an array index, or a nested path. Each read can return JSONB or SQL
text. Its result rules match PostgreSQL's built-in JSONB operators.

The extension reads selected parts of an external, uncompressed value.
On PostgreSQL 18 and 19, it can reuse one TOAST scan per lookup.
Inline and compressed inputs use PostgreSQL's complete-value functions.

<div class="doc-grid" markdown>

<div class="doc-card" markdown>

## Read forms

Use a text key, an integer array index, or a `text[]` path. Negative indexes
count from the end of an array.

</div>

<div class="doc-card" markdown>

## Result forms

JSONB results preserve JSON `null`. Text results return SQL `NULL` for JSON
`null`. Missing values also return SQL `NULL`.

</div>

</div>

## Transparent mode

Transparent mode can route the six built-in JSONB accessors through the
matching extension functions. It is off by default. The shared library must
be loaded before PostgreSQL plans the query.

```sql
LOAD 'jsonb_slice';
SET jsonb_slice.transparent = on;

SELECT document ->> 'name'
FROM records;
```

The mode covers common select lists and filters, common child plans, append
branches, and subplans. Calls outside this scope stay unchanged.

## SQL interface

| Function | Extension operator | PostgreSQL equivalent |
|---|---|---|
| `jsonb_slice_get(jsonb, text)` | `jsonb ~> text` | `jsonb -> text` |
| `jsonb_slice_get(jsonb, integer)` | `jsonb ~> integer` | `jsonb -> integer` |
| `jsonb_slice_get_text(jsonb, text)` | `jsonb ~>> text` | `jsonb ->> text` |
| `jsonb_slice_get_text(jsonb, integer)` | `jsonb ~>> integer` | `jsonb ->> integer` |
| `jsonb_slice_path(jsonb, text[])` | `jsonb ~#> text[]` | `jsonb #> text[]` |
| `jsonb_slice_path_text(jsonb, text[])` | `jsonb ~#>> text[]` | `jsonb #>> text[]` |

## What 0.6.0 contains

- six accessor signatures for key, index, and path reads;
- six operator signatures that call those accessors;
- partial traversal through nested objects and arrays;
- a complete-value fallback for unsupported storage forms;
- optional transparent replacement of built-in accessors in supported plan
  expressions;
- one TOAST scan per lookup on supported tables;
- fresh-install and 0.5.0 upgrade scripts;
- focused regression tests for functions, operators, storage, planning, and
  upgrades;
- versioned documentation and release automation.

## Current limits

- The partial path requires an external, uncompressed JSONB value.
- Each visited object lookup reads that object's key bytes.
- The final selected value is read completely.
- Transparent mode requires the library before query planning.
- Unsupported plan-expression locations keep the built-in accessor.
- The benchmark measures synthetic documents with the data already in memory.

!!! warning "Experimental work"
    Install this version only in a test database. This release makes no
    general performance claim.

[Install 0.6.0](getting-started.md){ .md-button .md-button--primary }
[Read the 0.6.0 notes](releases/0.6.0.md){ .md-button .md-button--primary }
