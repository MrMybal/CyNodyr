# Documentation sources

The human manual is authored in `manual/en` and `manual/fr`. Both languages use the same page IDs,
parents, explicit anchors and revisions. Generated output belongs in `../Documentation`; edit the
Markdown sources and rebuild rather than editing `DocData`.

Use **Node.js 22+** and a built **CyDoc 0.2.0** checkout or extracted official package. CyDoc is
not obtained from the npm registry. Follow the build instructions in that package, then set
`CYDOC_ROOT` to its root directory (containing `package.json`, `dist` and `tools`).

From this directory:

```sh
npm run build
npm run check
```

Alternatively, pass the package directory directly:

```sh
node build.mjs build /path/to/CyDoc
node build.mjs check /path/to/CyDoc
```

Both commands regenerate the export and fail on an incorrect CyDoc version, mismatched bilingual
page sets/anchors, invalid links, missing pages or outdated translations. CyDoc's translation
coverage cannot assess prose quality; review both languages after changing content.

Open `../Documentation/Documentation.html` directly and check navigation, search, language switching
and narrow layouts. Distribute the complete `Documentation` directory. No Node.js, web server,
media module or online service is needed to read it. Dependency notices are recorded in
`../THIRD_PARTY_NOTICES.md` and shipped in `Documentation/DocData/`.

Keep private work records in the ignored `internal/` directory, outside the human content roots.
