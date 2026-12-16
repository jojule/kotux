# Security and trust boundaries

Use trusted kernel and client code, trusted images and private storage.
Kotux does not provide a hardened isolation boundary for hostile guests.
A bug in the port, device or virtual CPU implementation may give guest code the
permissions of the host process.

Both peers map all guest RAM. The virtual CPU must enforce guest permissions,
honor translation invalidation and validate every byte range. Treat all
device messages as untrusted input. Keep root consoles, `ATTACH` descriptors
and file grants private. Bind network access only with explicit, time-limited
authorization. Revoke audio, file and forwarding grants at disconnect.

Protect the disk, checkpoint siblings and authentication key together.
Never import native state from another user or device. Checkpoint integrity
checks cannot protect a key controlled by the sender. The in-process
visionOS adapter shares the host's sandbox and failure domain.

## Reporting problems

Use [GitHub Issues](https://github.com/jojule/kotux/issues) for ordinary
bugs. For a suspected vulnerability, use the
[private reporting form](https://github.com/jojule/kotux/security/advisories/new).
If the form is unavailable, email Joonas Lehtinen at the address on
[jole.fi](https://jole.fi/). Keep security reports out of public issues.

Include the release or commit, platform, likely impact and minimal
reproduction steps. Omit disk images, checkpoint data, credentials and
unredacted logs.
