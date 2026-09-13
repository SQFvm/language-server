# Publishing the VS Code extension

The `Build and publish VS Code extension` GitHub Actions workflow builds the complete native
server project for Windows x86 and x64, runs its native tests, compiles the TypeScript client,
packages a `win32-x64` VSIX, and publishes stable GitHub Releases to the Visual Studio
Marketplace. The targeted package ensures that the Marketplace only offers the extension on a
platform for which the VSIX contains native executables. The x86 build remains as native CI
coverage; current `vsce` releases do not support a `win32-ia32` Marketplace target. Pull
requests and pushes to `master` perform the same build and packaging checks without publishing.

## One-time setup

1. Confirm that the `SQF-VM` publisher exists in the
   [Visual Studio Marketplace publisher portal](https://marketplace.visualstudio.com/manage/publishers/)
   and that the Microsoft account used for automation is allowed to publish for it. The value
   must match the `publisher` field in `clients/vscode/package.json`.
2. In Azure DevOps, create a Personal Access Token for **all accessible organizations** with
   only the **Marketplace > Manage** scope. Copy it immediately and record its expiry date.
3. In this GitHub repository, open **Settings > Environments** and create an environment named
   `vscode-marketplace`.
4. Add an environment secret named `VSCE_PAT` whose value is the Azure DevOps token. Using an
   environment secret keeps the credential unavailable to build and package jobs.
5. Recommended: add required reviewers to the environment and restrict deployment tags to
   `v*`. This adds an approval gate before the Marketplace credential becomes available.

Azure DevOps global PATs are scheduled for retirement on December 1, 2026. Before then, migrate
the publishing job to Microsoft Entra ID workload identity as soon as Microsoft documents the
supported GitHub Actions flow for Visual Studio Marketplace publishing.

## Publish a release

1. Update `version` in both `clients/vscode/package.json` and its lock file, for example with:

   ```console
   cd clients/vscode
   npm version 0.2.22 --no-git-tag-version
   ```

2. Merge that version change into `master` and wait for the workflow to pass.
3. Create a GitHub Release from that commit with a tag matching the package version, such as
   `v0.2.22`, and publish the release.
4. Approve the `vscode-marketplace` deployment if environment reviewers are enabled.
5. Download the `vscode-extension-win32-x64` artifact from the workflow run if a copy of the
   exact VSIX sent to the Marketplace is needed.

The workflow rejects a release when its tag (with an optional leading `v`) differs from the
extension version. Draft releases do not trigger it. GitHub prereleases are built and packaged
but deliberately not published to the Marketplace.

## Manual recovery publish

If a Marketplace publish failed after packaging succeeded, run the workflow from the GitHub
Actions page against the exact commit to publish, set **publish** to `true`, and approve the
environment deployment. The manual path publishes the version already present in
`clients/vscode/package.json`; it does not modify or increment versions.

Never place the token in the workflow file, repository files, logs, or command arguments. Rotate
it before expiry and update only the `VSCE_PAT` environment secret.
