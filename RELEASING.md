# Releasing ZeroZip

A tag starts the **release** workflow (`.github/workflows/release.yml`). It builds, tests, packs the
installer, signs it for the updater and creates a **draft** release. Nothing is public until you publish it.

## Checklist

1. **Bump the version.** `ZEROZIP_VERSION`, `ZEROZIP_VERSION_STR` and `ZEROZIP_PACKAGE_VERSION` in
   `src/resource.h`. `build.bat` stamps `ZEROZIP_PACKAGE_VERSION` into the menu package's manifest, so there is
   nothing else to edit. Commit.
2. **Tag and push.** The tag must match `ZEROZIP_VERSION_STR`, or the workflow stops.
   ```
   git tag vX.Y.Z
   git push origin vX.Y.Z
   ```
3. **Wait for CI.** The tests run first (the RAR groups skip, WinRAR isn't on the runner). Then it builds
   `ZeroZip-X.Y.Z-setup.exe`, signs it into `ZeroZip-X.Y.Z-setup.exe.sig` and creates the draft release.
   Running it by hand (Actions, **release**, Run workflow) on a branch only builds and tests, and keeps the
   installer as a run artifact.
4. **Check the draft.** Both assets are attached, `ZeroZip-X.Y.Z-setup.exe` and `ZeroZip-X.Y.Z-setup.exe.sig`.
   Write the release notes. The body already has the installer's SHA-256. Optionally download the installer and
   try it on a clean machine.
5. **Publish** the draft. The self-updater in older versions only sees a release once it is published, and
   it needs both assets.
6. **winget.** Copy the previous folder under `manifests/s/shanuflash/ZeroZip/` to the new version, set
   `PackageVersion`, `InstallerUrl` and the real `InstallerSha256` (the SHA-256 in the release body, or
   `Get-FileHash` on the downloaded installer), and the `ReleaseNotesUrl`. Run
   `winget validate --manifest <folder>`, then open the pull request to `microsoft/winget-pkgs`
   (`wingetcreate submit` does that).

## The RELEASE_SIGNING_KEY secret

The self-updater only installs a release whose `.sig` verifies against the public key built into ZeroZip.
The workflow signs with the matching private key, read from the repo secret `RELEASE_SIGNING_KEY`: the key
file, base64 encoded. Put it there once (PowerShell, in the repo folder, with the key file at `<path>`):

```
[Convert]::ToBase64String([IO.File]::ReadAllBytes("<path>")) | gh secret set RELEASE_SIGNING_KEY
```

The workflow decodes it into a temp file, runs `tools/sign-release.ps1 -Sign <installer> -Key <that file>`
and deletes the file in a step that runs even when signing fails. Keep the original key file somewhere
safe and offline: losing it means shipping a new public key in a build, and leaking it lets anyone sign
updates.

**Recommended:** keep the secret as it is for now, but consider moving it to a protected GitHub
environment named `release` (Settings, Environments: required reviewers, and only `v*` tags may deploy),
moving the secret there, and adding `environment: release` to the `release` job in the workflow. Then no
run can use the signing key without someone approving it, and a branch or a changed workflow can't reach it.

## Code signing with SignPath

The release jobs `sign-binaries` and `sign-installer` are ready but switched off (`if: false`), because
SignPath has to approve the project first. Order when on: build, sign `ZeroZip.exe` and
`ZeroZipShell.dll`, pack the installer from the signed files, sign the installer, then make the `.sig`
over the signed installer.

Once SignPath has approved the project (SignPath Foundation, free for open source):

1. In SignPath, create the project, a signing policy (for example `release-signing`) and two artifact
   configurations: one that signs `ZeroZip.exe` and `build/ZeroZipShell.dll` inside the zip (`build/ZeroZip.msix` is in the zip too and goes through unsigned), and one that signs the
   setup exe.
2. Add the SignPath API token as the repo secret `SIGNPATH_API_TOKEN`, with `gh secret set SIGNPATH_API_TOKEN`.
3. In `release.yml`, in both `sign-binaries` and `sign-installer`: delete the `if: false` line and replace the
   `REPLACE-WITH-...` values (organization id, project slug, signing policy slug, artifact configuration slug).
4. Add the attribution SignPath requires to `README.md` (for example under Download):

   > Free code signing provided by SignPath.io, certificate by SignPath Foundation

   Also remove the "isn't code-signed" SmartScreen note there once a signed release is out.
5. Push a test tag (or run the workflow by hand from a branch) and check that both signing requests
   finish, and that the installer in the draft shows the SignPath Foundation certificate in its properties.

Since the `.sig` is made last, over the final installer, the updater keeps working whether or not SignPath is on.
