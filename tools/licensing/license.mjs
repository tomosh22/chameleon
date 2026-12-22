#!/usr/bin/env node
// The vendor's licence tool (ADR-0050). Needs Node 18 or later and nothing else. Never part of the package.
//
//   node license.mjs keygen --out <dir>                 makes private.pem (keep it secret, back it up) and public.hex
//   node license.mjs issue --key private.pem --id C-1042 --holder "Example Ltd" --plan team --seats 5
//                          (--expires 2027-12-31 | --updates-until 2027-12-31) [--issued YYYY-MM-DD] [--out license.key]
//   node license.mjs show --public public.hex <license.key>
//
// --expires        a subscription: works until that day, plus 14 days of grace.
// --updates-until  a perpetual licence: works without an end, for every release made up to that day.
//
// The key format is described in core/cml_license/include/cml/license/key.h; tests/unit/license checks a key made by this tool.
import { createPrivateKey, createPublicKey, generateKeyPairSync, sign, verify } from 'node:crypto';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { parseArgs } from 'node:util';
import { fileURLToPath } from 'node:url';

const PREFIX = 'CML1.';
const SPKI_ED25519 = Buffer.from('302a300506032b6570032100', 'hex'); // the DER header in front of a raw Ed25519 public key

export function publicKeyHex(privatePem) {
  const der = createPublicKey(createPrivateKey(privatePem)).export({ type: 'spki', format: 'der' });
  return der.subarray(der.length - 32).toString('hex');
}

export function checkDay(name, text) {
  const date = new Date(`${text}T00:00:00Z`);
  if (!/^\d{4}-\d{2}-\d{2}$/.test(text) || Number.isNaN(date.getTime()) || date.toISOString().slice(0, 10) !== text) {
    throw new Error(`${name} must be a day that exists, as YYYY-MM-DD; got '${text}'`);
  }
  return text;
}

export function issue(privatePem, { id, holder, plan, seats = 1, issued, expires, updatesUntil }) {
  if (!id || !holder || !plan) throw new Error('a licence needs --id, --holder and --plan');
  if (!Number.isInteger(seats) || seats < 1) throw new Error(`--seats must be a whole number of at least 1; got '${seats}'`);
  // Without a date the key would work for ever, for every future release: too easy to do by leaving out an option.
  if (Boolean(expires) === Boolean(updatesUntil)) throw new Error('give exactly one of --expires (subscription) and --updates-until (perpetual)');
  const payload = { id, holder, plan, seats, issued: checkDay('--issued', issued ?? new Date().toISOString().slice(0, 10)) };
  if (expires) payload.expires = checkDay('--expires', expires);
  if (updatesUntil) payload.updates_until = checkDay('--updates-until', updatesUntil);
  const signedPart = PREFIX + Buffer.from(JSON.stringify(payload), 'utf8').toString('base64url');
  return `${signedPart}.${sign(null, Buffer.from(signedPart, 'ascii'), createPrivateKey(privatePem)).toString('base64url')}`;
}

export function show(publicHex, text) {
  const key = text.replace(/\s+/g, '');
  const dot = key.lastIndexOf('.');
  if (!key.startsWith(PREFIX) || dot < PREFIX.length) throw new Error('this is not a licence key');
  const publicKey = createPublicKey({ key: Buffer.concat([SPKI_ED25519, Buffer.from(publicHex.trim(), 'hex')]), format: 'der', type: 'spki' });
  if (!verify(null, Buffer.from(key.slice(0, dot), 'ascii'), publicKey, Buffer.from(key.slice(dot + 1), 'base64url'))) {
    throw new Error('the signature does not match this public key');
  }
  return JSON.parse(Buffer.from(key.slice(PREFIX.length, dot), 'base64url').toString('utf8'));
}

function main(argv) {
  const { values: o, positionals } = parseArgs({
    args: argv, allowPositionals: true,
    options: Object.fromEntries(['out', 'key', 'id', 'holder', 'plan', 'seats', 'issued', 'expires', 'updates-until', 'public'].map((n) => [n, { type: 'string' }])),
  });
  const need = (name) => { if (!o[name]) throw new Error(`--${name} is missing`); return o[name]; };
  switch (positionals[0]) {
    case 'keygen': {
      const dir = need('out');
      const secret = join(dir, 'private.pem');
      // Replacing it would make every licence sold so far unrenewable with the shipped product.
      if (existsSync(secret)) throw new Error(`${secret} exists already; refusing to replace it`);
      mkdirSync(dir, { recursive: true });
      const pem = generateKeyPairSync('ed25519').privateKey.export({ type: 'pkcs8', format: 'pem' });
      writeFileSync(secret, pem, { mode: 0o600, flag: 'wx' });
      writeFileSync(join(dir, 'public.hex'), `${publicKeyHex(pem)}\n`);
      console.log(`private key: ${secret}  (secret: anyone who has it can issue licences)`);
      console.log(`public key:  ${publicKeyHex(pem)}`);
      return;
    }
    case 'issue': {
      const text = issue(readFileSync(need('key'), 'utf8'), {
        id: o.id, holder: o.holder, plan: o.plan, seats: o.seats === undefined ? 1 : Number(o.seats), issued: o.issued, expires: o.expires, updatesUntil: o['updates-until'],
      });
      if (o.out) writeFileSync(o.out, `${text}\n`); else console.log(text);
      return;
    }
    case 'show':
      if (!positionals[1]) throw new Error('name the licence file');
      console.log(JSON.stringify(show(readFileSync(need('public'), 'utf8'), readFileSync(positionals[1], 'utf8')), null, 2));
      return;
    default:
      throw new Error('usage: license.mjs keygen|issue|show ... (see the comment at the top of the file)');
  }
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  try { main(process.argv.slice(2)); } catch (error) { console.error(`license: ${error.message}`); process.exit(1); }
}
