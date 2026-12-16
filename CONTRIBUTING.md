# Contributing

## Reporting a problem

We track bugs, build failures and documentation problems in
[GitHub Issues](https://github.com/jojule/kotux/issues). If an issue
already exists, add any new details there. For a new issue, include the
Kotux version or commit, device, OS and the shortest steps that reproduce
the problem. Describe what you expected and what happened. For build
failures, include the command and toolchain versions.

Remove sensitive details from logs. Report suspected vulnerabilities
[privately](SECURITY.md).

## Preparing a change

Start with [building](docs/building.md) and the [Kotux Machine ABI](docs/machine-interface.md).
Keep host-specific UI, credentials, distribution identities, disk images
and policy outside this repository. A public client must be buildable
against include/kotux without importing kernel or service headers.

Preserve upstream notices and patch ordering. Mark new source files
according to [LICENSE](LICENSE). Kernel contributions follow Linux's
COPYING terms. Use `GPL-2.0-only` for original driver implementations
and `GPL-2.0 WITH Linux-syscall-note` for new GPLv2-only Linux UAPI
headers. Keep the Kotux Machine ABI headers MIT-licensed.

Start each kernel patch with `Kotux changes on YYYY-MM-DD` and a short
description on the next line. Append new revision dates to the first
line, separated by a comma and a space. Source preparation copies the
dates into the modified files. Document upstream imports in
[AUTHORS](AUTHORS) and keep their original terms and notices.

Include a focused test and documentation for a behavior change.
Describe the compatibility impact on older clients, absent providers,
halted disks and suspended machines. Document the SDKs and hardware
actually exercised. Keep release binaries out of Git.

Before submission run scripts/test.sh and exercise any affected platform
builds. Changes involving memory or persistence also need a real guest
save, process replacement, restore and clean halt on a disposable disk.
