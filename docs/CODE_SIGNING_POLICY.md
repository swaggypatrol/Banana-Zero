# Code signing policy

Banana-Zero has applied to the [SignPath Foundation](https://signpath.org) for free code signing.
The release plug-in remains unsigned while setup is pending. Once signing is active, this page and
the README will credit the service with the wording “Free code signing provided by
[SignPath.io](https://about.signpath.io), certificate by [SignPath Foundation](https://signpath.org)”.

## Signing scope

Only Banana-Zero's `dxgi.dll` is eligible for signing. The [build workflow](../.github/workflows/build.yml)
compiles the tagged commit on a GitHub-hosted Windows machine. It checks the embedded `git describe`
stamp and records the file size and SHA-256 digest before uploading the DLL. Before approving a signing
request, the maintainer must run the [GPU tests](../GUIDE.md#tests) and play the tested games with that
same binary on an NVIDIA RTX 50 PC.

Users supply NVIDIA's `nvngx_dlssnr.dll` separately. Banana-Zero never distributes or signs it.

## Team roles

| Role | Members |
|---|---|
| Committers and reviewers | [swaggypatrol](https://github.com/swaggypatrol) |
| Approvers | [swaggypatrol](https://github.com/swaggypatrol) |

Changes reach `main` only through pull requests in this repository. Much of the code is written by AI coding
assistants working for the maintainer, in the maintainer's account. Contributions from anyone else are reviewed by a
reviewer before they are merged. Every signing request is approved by hand by an approver. All members must use
multi-factor authentication for GitHub and SignPath.

## Privacy

This program will not transfer any information to other networked systems unless specifically requested by the user
or the person installing or operating it. Banana-Zero contains no networking code. It writes only its log files
(`dlssnr.log`, `dlssnr.prev.log`) and settings file (`dlssnr.ini`) in the game's folder, and the NR model's own data
and, when asked for, frame dumps under `%LOCALAPPDATA%\Banana-Zero`.

## Installing and removing

Banana-Zero has no installer and changes no system setting. Copy its `dxgi.dll` beside the game executable.
Follow the [upgrade and removal instructions](../GUIDE.md#upgrading-and-removing-banana-zero) to remove
the plug-in or retire a companion DLL from an earlier version.
