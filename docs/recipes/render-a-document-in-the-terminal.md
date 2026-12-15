# Render a Markdown document in the terminal

Use this when you want to read a document, with its headings, lists and code, without leaving DuckDB.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

## Make the input

```bash
printf '# Deploy guide\n\nRun **one** command.\n\n```bash\nmake install\n```\n\n- Stop the service\n- Start the new one\n' > guide.md
cat > render.sql <<'EOF'
LOAD markdown;
LOAD duck_block_utils;
SELECT duck_blocks_render_ansi(
  (SELECT list(b ORDER BY element_order) FROM read_markdown_blocks('guide.md') b),
  60, 'dark');
EOF
```

## Run it

The `sed` command removes the colour codes so that this page can show the text. Leave it out to see the colours.

```bash
duckdb -list -noheader < render.sql | sed 's/\x1b\[[0-9;]*m//g'
```

## Output

```text
▍ Deploy guide

Run one command.

┃ bash
┃ make install
  • Stop the service
  • Start the new one
```

## Notes and limits

- The second argument is the wrap width. Leave it out to detect the terminal width.
- The third argument is the theme, `dark` or `light`.
- Use `-list -noheader`. The default table output does not show the line breaks.
- For long documents, pipe to `less -R` instead of `sed`.

Combines with: `read_html_blocks` from `webbed`, which gives the same blocks for HTML (not tested here).

Tested on DuckDB 2.0.1, duck_block_utils 4.3.0 (markdown 1.11.0 reads the file).
