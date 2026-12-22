# Selling Chameleon: the owner's guide

What has to happen once, for every release, and for every customer. This file is not in the package.

## Once, before the first sale

1. **Make the signing key for licences**, on a computer you trust:

   ```
   node tools/licensing/license.mjs keygen --out <a folder outside the repository>
   ```

   `private.pem` signs licences. Whoever has it can issue them, and without it you cannot issue any: keep two copies offline (a password
   manager and a USB stick, for example), and never put it into the repository, a CI secret or a mail. `public.hex` is not secret.
2. **Give CI the public key:** repository Settings > Secrets and variables > Actions > *Variables* > `CML_LICENSE_PUBLIC_KEYS` = the content of
   `public.hex`. The release workflow refuses to build without it.
3. **Set the seller's name:** the variable `CML_COMPANY_NAME` (shown by Windows for the programs and the installer).
4. **Get a code-signing certificate** and put it into the *secrets* the release workflow reads (below). Without one, Windows
   SmartScreen warns every customer, and antivirus products distrust a DLL that is loaded into other programs.
5. **Finish the licence agreement:** `EULA.txt` is a draft of the agreement with your customers (the package and the installer show it as `LICENSE`; the repository's own `LICENSE`,
   which governs the source code, is a different text). Have a lawyer review it, fill in the [square brackets], and delete the draft paragraph.
   The release workflow fails for a version of 1.0.0 or later while the word DRAFT is in it, and warns before that.
6. **Publish the extensions** under your own publisher accounts, if you want them in the marketplaces: `integrations/vscode/package.json` and
   `integrations/vs/src/Chameleon.Vsix/source.extension.vsixmanifest` name the publisher `chameleon`. They are also in the package as `.vsix` files.
7. Check that nobody else has a trademark on the name in your field.
8. **Finish the product page:** `site/index.html` is a draft (one file, no scripts, any web host will do). What only you can fill in is marked with
   `class="todo"`: price, checkout, download link, company, contact. Its claims were checked against the code and `docs/KNOWN_LIMITATIONS.md`; check them again when either changes.

### Signing secrets (one of the two)

| Way | Secrets |
|---|---|
| A `.pfx` file | `CML_SIGN_PFX_BASE64` (the file, base64), `CML_SIGN_PFX_PASSWORD` |
| Azure Artifact Signing (formerly Trusted Signing) | `CML_SIGN_AZURE_ENDPOINT`, `CML_SIGN_AZURE_ACCOUNT`, `CML_SIGN_AZURE_PROFILE`, `AZURE_TENANT_ID`, `AZURE_CLIENT_ID`, `AZURE_CLIENT_SECRET` |

Certificate authorities issue new code-signing keys on hardware only (a USB token or a cloud HSM), so a `.pfx` is usually an older or an internal
certificate. With a USB token, build on your own computer: `tools/package/package.ps1 -Strict -Installer -RequireSigned` with `CML_SIGN_THUMBPRINT` set.
`tools/package/sign.ps1` describes every variable. The Azure way is written to its documentation and **has not been run**: there was no account to try it with.

## For every release

1. Set the version in `CMakeLists.txt` (`project(Chameleon VERSION ...)`), `integrations/vscode/package.json` (and its lock file) and
   `source.extension.vsixmanifest`. `node tools/package/check_versions.mjs` says whether they agree.
2. Merge to `main` with every workflow green, then push a tag: `git tag v0.2.0 && git push origin v0.2.0`.
3. The `release` workflow builds, signs, tests the package and the installer, and makes a **draft** release on GitHub with the installer, the zip and
   the SHA-256 sums. The symbols zip is attached to the workflow run only: **download it and keep it for as long as you support the version**, because a
   customer's crash dump cannot be read without it.
4. Install it yourself, look at it, then publish it where your customers get it. (The repository is private: customers cannot see its releases.)

A release without a signing certificate is refused, unless you start the workflow by hand and tick *allow unsigned*.

## For every customer

```
node tools/licensing/license.mjs issue --key private.pem --id C-1042 --holder "Example Ltd" --plan team --seats 5 --expires 2027-12-31 --out C-1042.key
```

* `--expires`: a subscription. It works until that day and 14 days longer, with a warning.
* `--updates-until`: a perpetual licence. It works without an end, for every release made up to that day.
* Send the `.key` file. The customer runs `cml_broker license install C-1042.key`; build machines set `CML_LICENSE_KEY`.
* Keep a list of what you issued (number, name, seats, dates): the tool keeps none, and a key cannot be recalled before its end.
* `node tools/licensing/license.mjs show --public public.hex C-1042.key` reads a key back.

The seats are stated in the key and agreed in the contract; the program does not count them. Prices, a shop and invoices are not part of this repository. A
merchant of record (a shop that sells in its own name and handles VAT) can call `license.mjs` from its order webhook on a server of yours.

## When a customer has a problem

Ask for the id (`CMLnnnn`) and for the zip that `scripts\cml-support.ps1` makes. Crash dumps open in Visual Studio or WinDbg together with the
symbols zip of the same version.

## If the private key is lost or stolen

* **Lost:** make a new pair, and set `CML_LICENSE_PUBLIC_KEYS` to `<new>,<old>`: existing licences keep working and new ones are signed with the new key.
* **Stolen:** make a new pair, set the variable to the new key only, make a release, and send every customer a new licence for it. Releases that are out keep accepting
  keys signed with the stolen one.
