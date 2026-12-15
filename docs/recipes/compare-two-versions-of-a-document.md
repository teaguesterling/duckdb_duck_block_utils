# See what changed between two versions of a document

Use this when you want the changed parts of a document, not a line-by-line diff of the file.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

## Make the input

```bash
printf '# Deploy guide\n\nIntro.\n\n## Install\n\nRun this:\n\n```bash\nmake\n```\n\n## Rollback\n\nUse the previous tag.\n' > v1.md
printf '# Deploy guide\n\nIntro.\n\n## Install\n\nRun this:\n\n```bash\nmake install\n```\n\n## Verify\n\nCheck the health page.\n\n## Rollback\n\nUse the previous tag.\n' > v2.md
```

## Query

```sql
CREATE TABLE d AS
SELECT filename, list(b ORDER BY element_order) AS blocks
FROM read_markdown_blocks('v*.md', filename := true) b GROUP BY filename;

SELECT change, element_type, content
FROM duck_blocks_diff((SELECT blocks FROM d WHERE filename = 'v1.md'),
                      (SELECT blocks FROM d WHERE filename = 'v2.md'));

SELECT coalesce(a.section_path, b.section_path) AS section,
       CASE WHEN a.section_path IS NULL THEN 'added'
            WHEN b.section_path IS NULL THEN 'removed'
            ELSE 'changed' END AS what
FROM duck_blocks_sections((SELECT blocks FROM d WHERE filename = 'v1.md')) a
FULL JOIN duck_blocks_sections((SELECT blocks FROM d WHERE filename = 'v2.md')) b
  ON a.section_path = b.section_path
WHERE a.content IS DISTINCT FROM b.content
ORDER BY section;
```

## Output

```text
┌─────────┬──────────────┬────────────────────────┐
│ change  │ element_type │        content         │
├─────────┼──────────────┼────────────────────────┤
│ ADDED   │ code         │ make install           │
│ ADDED   │ heading      │ Verify                 │
│ ADDED   │ paragraph    │ Check the health page. │
│ REMOVED │ code         │ make                   │
└─────────┴──────────────┴────────────────────────┘
┌──────────────────────┬─────────┐
│       section        │  what   │
├──────────────────────┼─────────┤
│ deploy-guide/install │ changed │
│ deploy-guide/verify  │ added   │
└──────────────────────┴─────────┘
```

## Notes and limits

- `duck_blocks_diff` compares blocks. A changed code block shows as `REMOVED` and `ADDED`.
- The second query gives one row for each section that differs, by `section_path`.
- A renamed heading shows as one removed section and one added section.
- The section query compares plain text. A change to bold or italic only does not show there.

Combines with: [Pull one section out of a document by its heading](pull-one-section-from-a-document.md), to read a changed section.

Tested on DuckDB 2.0.1, duck_block_utils 4.3.0 (markdown 1.11.0 reads the files).
