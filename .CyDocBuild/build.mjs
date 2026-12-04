import { readFileSync, readdirSync, copyFileSync, writeFileSync } from 'node:fs';
import { resolve, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';

const workspace = dirname(fileURLToPath(import.meta.url));
const command = process.argv[2] ?? 'build';
if (!['build', 'check'].includes(command)) throw new Error('Expected build or check.');
const cydocRoot = process.argv[3] ?? process.env.CYDOC_ROOT;
if (!cydocRoot) throw new Error('Set CYDOC_ROOT or pass a built CyDoc 0.2.0 package directory as the second argument.');
const root = resolve(cydocRoot);
const pkg = JSON.parse(readFileSync(resolve(root, 'package.json'), 'utf8'));
if (pkg.name !== 'cydoc' || pkg.version !== '0.2.0') {
  throw new Error(`CyDoc 0.2.0 required; found ${pkg.name} ${pkg.version}.`);
}
if (Number(process.versions.node.split('.')[0]) < 22) throw new Error('Node.js 22+ required.');

// Every public original must have a current translation and matching stable anchors.
const localeDir = locale => resolve(workspace, 'manual', locale);
const files = locale => readdirSync(localeDir(locale)).filter(f => f.endsWith('.md')).sort();
if (JSON.stringify(files('en')) !== JSON.stringify(files('fr'))) throw new Error('English/French page sets differ.');
for (const file of files('en')) {
  const en = readFileSync(resolve(localeDir('en'), file), 'utf8');
  const fr = readFileSync(resolve(localeDir('fr'), file), 'utf8');
  for (const key of ['id', 'parent', 'order']) {
    const value = text => text.match(new RegExp(`^${key}: (.+)$`, 'm'))?.[1] ?? '';
    if (value(en) !== value(fr)) throw new Error(`${file}: mismatched ${key}.`);
  }
  const anchors = text => [...text.matchAll(/\{#([^}]+)\}/g)].map(m => m[1]).sort();
  if (JSON.stringify(anchors(en)) !== JSON.stringify(anchors(fr))) throw new Error(`${file}: mismatched anchors.`);
}

const result = spawnSync(process.execPath, [resolve(root, 'tools/cli.mjs'), command,
  resolve(workspace, 'cydoc.config.json')], { cwd: workspace, stdio: 'inherit' });
if (result.error) throw result.error;
if (result.status === 0) {
  // Keep the native reader; customize only its document metadata, with no nonexistent favicon.
  const entry = resolve(workspace, '../Documentation/Documentation.html');
  const html = readFileSync(entry, 'utf8')
    .replace('<html lang="fr">', '<html lang="en">')
    .replace('<title>CyDoc — Documentation</title>', '<title>CyNodyr — Documentation</title>')
    .replace('CyDoc — votre documentation, partout. Lecteur local et multilingue pour vos applications.',
      'CyNodyr 0.2.3 — C++20 networking manual in English and French.')
    .replace(/\s*<link rel="icon"[^>]+>/, '');
  writeFileSync(entry, html);
  copyFileSync(resolve(workspace, '../THIRD_PARTY_NOTICES.md'),
    resolve(workspace, '../Documentation/DocData/THIRD_PARTY_NOTICES.md'));
}
process.exitCode = result.status ?? 1;
