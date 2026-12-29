# Networking

The port provides IPv4 networking backed by Darwin sockets. The base
configuration disables IPv6. A guest listener alone grants no host
forwarding permission. A client controls exposure through the control
socket.

## Guest DNS and boot

On a fresh cloud image the [default supervisor](../kernel/local-init)
can replace the guest's `/etc/resolv.conf` with `nameserver 1.1.1.1`.
Applications using that resolver may send DNS queries to this external
service. See [boot and consoles](virtual-devices.md) for the exact
conditions and how to supply your own configuration.

For local boot send a zero port and empty key with `START`. Otherwise
the disk must supply `/sbin/kotux-init`. A nonempty key must be the
68-character base64 blob of an SSH Ed25519 public key, without its
type prefix or comment. The kernel passes it as `kotuxkey` on the guest
command line. When both a key and a nonzero port are supplied the service
opens that host TCP port on IPv4 loopback and relays it to guest port
2222. This boot listener is separate from timed forwarding.

## Timed forwarding

`SESSION` and `FORWARD` return zero on success or a Darwin errno on
failure. Use host byte order for port numbers and seconds. For a nonzero
forwarding port choose 1024–65535, excluding 2222, 2223 and the boot
listener port. All timed forwards share one deadline. A positive duration
of 1–7,200 seconds starts a session while the machine is running or saving.
Use a zero duration on subsequent `FORWARD` requests to keep that deadline.

| Operation | Contract |
| --- | --- |
| PORTS_VERSION | Poll for changes without fetching the listener list. |
| PORTS | Supply capacity up to PORT_LIMIT. The result is the total. Read at most capacity entries of struct kotux_port. Retry after a version change. |
| WIFI | Supply the selected host Wi-Fi interface index. The result is its IPv4 address in network byte order or zero if unavailable. |
| SESSION | Supply preview port and a positive duration. Zero port starts the session without a listener. A nonzero port reserves a loopback forward. |
| FORWARD | Supply port, nonzero listener ID, interface index, IPv4 address and duration. Use zero index and address for loopback or the index and matching WIFI result for Wi-Fi. |
| CLOSE_PORT | Supply the port and a Wi-Fi flag (0 for loopback, 1 for Wi-Fi). |
| END_SESSION | Revoke all timed forwards while the guest continues. |
| PAUSE_NETWORK | Close the boot listener and all timed forwards. |

Each direction of a forwarded connection ends by itself. So a visitor can close its
sending side and still get the answer. After the first end the other direction may be
silent for up to 60 seconds, then the connection is closed. A port that is revoked ends
both directions at once.

A listener ID changes when a listening socket is replaced. Never transfer
an old grant solely because the new process has the same port number.
Resolve interface identity and ask for any host permissions before sharing.
Grants and Darwin descriptors do not survive machine replacement. Treat
network loss, background suspension and restoration as disconnects.
