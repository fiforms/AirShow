# Security policy

## Reporting a vulnerability

AirShow is a young project and security discussion happens in the open: report
suspected vulnerabilities as a public issue, or send a pull request with a fix and a
test. Please include the AirShow version or commit, the protocol involved (AirPlay,
Google Cast, Miracast, DLNA, the web interface), and the input or steps that trigger
the problem. A crash log or a captured request helps.

This will change to private reporting (GitHub private vulnerability reporting) once
AirShow is in wider production use; this file will say so when it does.

## Scope

AirShow listens on the local network, so anything a device on the same network can
send is in scope: malformed or oversized protocol messages, approval and pairing
bypasses, memory exhaustion, hangs, and crashes. See `docs/security-review.md` for
the review that shaped the current limits and tests.

Problems in the vendored UxPlay code or in libupnp are best also reported to those
projects.
