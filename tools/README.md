# tools

Small, self-contained helpers. Each one is runnable on its own and writes only
to stdout.

| Tool | Purpose |
|---|---|
| `pe-imports.ps1` | Lists a PE file's import table, one `module<TAB>function` line each |

```shell
pwsh -NoProfile -File tools/pe-imports.ps1 -Exe <path-to-Bayonetta.exe>
```

`docs/imports-full.txt` is this tool's output for an unmodified Steam
executable. If the two disagree, the executable has changed and the inventory
in `docs/imports.md` needs revisiting.
