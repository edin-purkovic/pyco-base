# pyco base document (.pdoc) for VS Code

Syntax highlighting for pyco base's text format (`docs/document.md`): record headers,
attribute keys, numbers, identifiers, strings with escapes, block rows, comments.
A TextMate grammar, so any editor that reads those (Cursor, Sublime, Zed) can use
`syntaxes/pdoc.tmLanguage.json` directly.

Install by linking the folder into VS Code's extensions directory, then reload the window:

```
ln -s "$(pwd)/tools/vscode-pdoc" ~/.vscode/extensions/pyco-pdoc
```

No build step; edit the grammar and reload to see changes.
