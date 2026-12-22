// node html.mjs <out dir> <version> <file.md>...: one self-contained page per document (no scripts, nothing loaded from a network), for people whose
// Windows opens .md in Notepad. Links between the given documents are kept working; headings get the ids GitHub gives them.
import { readFileSync, writeFileSync } from 'node:fs';
import { basename, join } from 'node:path';
import { Marked } from 'marked';

const [out, version, ...files] = process.argv.slice(2);
if (!out || !version || files.length === 0) {
  console.error('usage: node html.mjs <out dir> <version> <file.md>...');
  process.exit(2);
}
const pages = files.map((f) => basename(f, '.md'));
const escape = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
const plain = (html) => html.replace(/<[^>]*>/g, '').replace(/&amp;/g, '&').replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&quot;/g, '"').replace(/&#39;/g, "'");

const css = `
:root{color-scheme:light dark;--bg:#fff;--fg:#1d2524;--dim:#5b6a67;--line:#d8e0de;--code:#f2f6f5;--link:#0f6b57}
@media(prefers-color-scheme:dark){:root{--bg:#141918;--fg:#dfe7e5;--dim:#94a5a1;--line:#2d3836;--code:#1e2624;--link:#7fd6b4}}
body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.6 "Segoe UI",system-ui,sans-serif}
nav{border-bottom:1px solid var(--line);padding:.7rem 1.5rem;display:flex;gap:1.25rem;flex-wrap:wrap;font-size:.92rem}
nav b{margin-right:auto}nav a[aria-current]{color:var(--fg);font-weight:600;text-decoration:none}
main{max-width:54rem;margin:0 auto;padding:1.5rem 1.5rem 5rem;overflow-wrap:break-word}
a{color:var(--link)}h1,h2,h3{line-height:1.25;margin:2.2rem 0 .7rem}h1{margin-top:.6rem}
h2{border-bottom:1px solid var(--line);padding-bottom:.3rem}:target{background:color-mix(in srgb,var(--link) 18%,transparent)}
code{font:.88em/1.5 Consolas,"Cascadia Mono",monospace;background:var(--code);padding:.12em .3em;border-radius:3px}
pre{background:var(--code);border:1px solid var(--line);border-radius:5px;padding:.8rem 1rem;overflow-x:auto}pre code{padding:0;background:none}
.t{overflow-x:auto}table{border-collapse:collapse}th,td{border:1px solid var(--line);padding:.4rem .7rem;text-align:left;vertical-align:top}`;

const titles = { QUICKSTART: 'Quickstart', TROUBLESHOOTING: 'Troubleshooting', BUILD_REQUIREMENTS: 'Build requirements', KNOWN_LIMITATIONS: 'Known limitations', PRIVACY: 'Privacy' };
let broken = 0;
for (const file of files) {
  const name = basename(file, '.md');
  const used = new Map();
  const ids = new Set();
  const marked = new Marked({ gfm: true });
  marked.use({
    renderer: {
      heading({ tokens, depth }) {
        const html = this.parser.parseInline(tokens);
        let id = plain(html).trim().toLowerCase().replace(/[^\p{L}\p{N}\s_-]/gu, '').replace(/\s/g, '-');
        const n = used.get(id) ?? 0;
        used.set(id, n + 1);
        if (n > 0) id += `-${n}`;
        ids.add(id);
        return `<h${depth} id="${escape(id)}">${html}</h${depth}>\n`;
      },
      link({ href, tokens }) {
        const text = this.parser.parseInline(tokens);
        const m = /^(?:docs\/|\.\/)?([A-Z_]+)\.md(#.*)?$/.exec(href);
        if (m && pages.includes(m[1])) return `<a href="${m[1]}.html${escape(m[2] ?? '')}">${text}</a>`;
        // A document that is not in the package: the words without a dead link.
        return /^(https?:|mailto:|#)/.test(href) ? `<a href="${escape(href)}">${text}</a>` : text;
      },
      html({ text }) { return escape(text); }, // the documents hold no HTML; a stray <name> is text
    },
  });
  const body = marked.parse(readFileSync(file, 'utf8')).replace(/<table>/g, '<div class="t"><table>').replace(/<\/table>/g, '</table></div>');
  for (const [, anchor] of body.matchAll(/href="#([^"]*)"/g)) {
    if (!ids.has(decodeURIComponent(anchor))) { console.error(`${name}.md links to a missing heading #${anchor}`); broken++; }
  }
  const nav = pages.map((p) => `<a href="${p}.html"${p === name ? ' aria-current="page"' : ''}>${titles[p] ?? p}</a>`).join('');
  writeFileSync(join(out, `${name}.html`), `<!DOCTYPE html>\n<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>${titles[name] ?? name} - Chameleon</title><style>${css}</style></head>\n<body><nav><b>Chameleon ${escape(version)}</b>${nav}</nav><main>\n${body}</main></body></html>\n`);
}
process.exit(broken === 0 ? 0 : 1);
