# Pull one section out of a document by its heading

Use this when you need one part of a document, not the whole file.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

## Make the input

```bash
printf '# Deploy guide\n\nIntro.\n\n## Install\n\nRun `make install`.\n\n```bash\nmake install\n```\n\n## Rollback\n\nUse the **previous** tag.\n\n- Stop the service\n- Start the old one\n' > guide.md
```

## Query

```sql
CREATE TABLE doc AS
SELECT list(b ORDER BY element_order) AS blocks FROM read_markdown_blocks('guide.md') b;

SELECT section_path, level, title
FROM duck_blocks_sections((SELECT blocks FROM doc));

.mode list
.headers off
SELECT duck_blocks_to_md(blocks)
FROM duck_blocks_sections((SELECT blocks FROM doc))
WHERE section_path = 'deploy-guide/install';
```

## Output

````text
┌───────────────────────┬───────┬──────────────┐
│     section_path      │ level │    title     │
├───────────────────────┼───────┼──────────────┤
│ deploy-guide          │ 1     │ Deploy guide │
│ deploy-guide/install  │ 2     │ Install      │
│ deploy-guide/rollback │ 2     │ Rollback     │
└───────────────────────┴───────┴──────────────┘
Run `make install`.

```bash
make install
```
````

## Notes and limits

- `section_path` joins the heading ids from the top, so two headings with the same name stay apart.
- A section holds its own text only. A subsection is a separate row.
- `blocks` does not include the heading. `duck_blocks_to_md` turns the blocks back into Markdown.
- Text before the first heading is in no section.

Combines with: `panduck` and `webbed`, which read other formats into the same blocks (not tested here).

Tested on DuckDB 2.0.1, duck_block_utils 4.3.0 (markdown 1.11.0 reads the file).
