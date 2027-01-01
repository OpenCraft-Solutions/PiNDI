# Releasing

Releases are made by the **Release** workflow in GitHub Actions. It runs the tests, waits for approval, then builds
the files, signs the agent's update package and publishes the release with its tag.

## Publish a version

1. In a pull request, raise the component's `VERSION` (`agent/VERSION` or `endpoint-manager/VERSION`) and add its
   release notes as `docs/release-notes/<component>-v<version>.md`, for example `agent-v2.2.0.md`. The install
   instructions and the SHA-256 are added to them when publishing. Merge it into `main`.
2. **Actions → Release → Run workflow**: leave the branch on `main`, choose the component, and run it.
3. When the tests have passed (a few minutes), the run waits: open it, **Review deployments**, tick **release**,
   **Approve and deploy**.

| Component | Published | Tag |
| --- | --- | --- |
| `agent` | `pindi-update-<version>.tar.gz`, signed; the repository's latest release | `agent-v<version>` |
| `endpoint-manager` | `pindi-endpoint-manager-<version>.zip`: the manager, and the agent it installs on new Pis | `endpoint-manager-v<version>` |

A version such as `2.2.0-rc1` is published as a pre-release. A version that is released already, or older than one
that is, is refused.

**Try it out** does everything but publish: the files are on the run's page for 3 days. It also takes a version that
is released already.

## Who can publish

- The `release` environment (**Settings → Environments → release**) has the required reviewers: a run publishes
  nothing until one of them approves it. It only takes runs of `main`.
- `RELEASERS` in [release.yml](../.github/workflows/release.yml): anyone else's run stops at its first step.

To let someone else publish, add them to both. Someone with write access to the repository can still make a release
by hand on GitHub, but not sign one, and devices only install signed packages.

## The signing key

Devices only install packages signed with the key whose public half is `agent/update-key.pub`. The private key is
the `release` environment's secret `PINDI_UPDATE_SIGNING_KEY`: only the publishing job can read it, after the
approval. GitHub never shows it again, so **keep your own backup** of `~/.pindi/update-signing-key.pem`: without
it, devices can only be updated by running `install.sh` on them. To set it:

```sh
gh secret set PINDI_UPDATE_SIGNING_KEY --env release < ~/.pindi/update-signing-key.pem
```

## Tests

The **Tests** workflow runs `tests/run.sh` on every pull request and on `main`, on a PC (amd64) and on ARM (arm64).
It downloads the NDI SDK from NDI for its headers; the SDK is not part of any release.
