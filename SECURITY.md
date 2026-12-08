# Security policy

## Reporting a vulnerability

Please report suspected vulnerabilities privately, not in a public issue or pull
request: use **Report a vulnerability** on the repository's *Security* tab
(GitHub private vulnerability reporting).

Useful details: the AirShow version or commit, the protocol involved (AirPlay,
Google Cast, Miracast, DLNA, the web interface), and the input or steps that trigger
the problem. A crash log or a captured request helps.

## Scope

AirShow listens on the local network, so anything a device on the same network can
send is in scope: malformed or oversized protocol messages, approval and pairing
bypasses, memory exhaustion, hangs, and crashes. See `docs/security-review.md` for
the review that shaped the current limits and tests.

Vulnerabilities in the vendored UxPlay code or in libupnp should also be reported to
their projects.
