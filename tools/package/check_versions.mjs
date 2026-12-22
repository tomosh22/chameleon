// node tools/package/check_versions.mjs [vX.Y.Z]: every file that states the product's version states the same one (and the tag's).
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..', '..');
const read = (p) => readFileSync(join(root, p), 'utf8');
const lock = JSON.parse(read('integrations/vscode/package-lock.json'));
const found = {
  'CMakeLists.txt': /project\(\s*Chameleon[^)]*?VERSION\s+([0-9.]+)/.exec(read('CMakeLists.txt'))?.[1],
  'integrations/vscode/package.json': JSON.parse(read('integrations/vscode/package.json')).version,
  'integrations/vscode/package-lock.json': lock.version,
  'integrations/vscode/package-lock.json (packages)': lock.packages?.['']?.version,
  'integrations/vs/src/Chameleon.Vsix/source.extension.vsixmanifest': /<Identity[^>]*\sVersion="([^"]+)"/.exec(read('integrations/vs/src/Chameleon.Vsix/source.extension.vsixmanifest'))?.[1],
};
const tag = process.argv[2];
if (tag) found['the tag'] = /^v([0-9]+\.[0-9]+\.[0-9]+)$/.exec(tag)?.[1] ?? `'${tag}' (not vX.Y.Z)`;
const versions = new Set(Object.values(found));
for (const [where, version] of Object.entries(found)) console.log(`${version ?? 'none'}  ${where}`);
if (versions.size !== 1 || versions.has(undefined)) {
  console.error('the versions differ');
  process.exit(1);
}
