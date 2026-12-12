# Security Policy

## Supported versions

| Version | Supported |
|---|---|
| `main` | yes (no release yet; the first will be 0.1.0) |

Once releases exist, security fixes go to the latest minor release line only. Before 1.0, upgrade
to the newest 0.y.z release to receive fixes.

## Reporting a vulnerability

**Do not open a public issue.** Use GitHub's
[private vulnerability reporting](https://docs.github.com/code-security/security-advisories/guidance-on-reporting-and-writing-information-about-vulnerabilities/privately-reporting-a-security-vulnerability)
(["Report a vulnerability"](https://github.com/aoreshkov/libkamak/security/advisories/new) under the Security tab).

Please include affected versions, a description, and a reproducer if possible (fuzz inputs are welcome).

## Response targets

| Step | Target |
|---|---|
| Acknowledge and triage | 2 business days |
| Fix for CVSS ≥ 7.0 (P0) | 7 days |
| Coordinated disclosure | after a fixed release, normally within 90 days |

Fixes ship as patch releases on the latest minor version and are announced through GitHub Security
Advisories, with a CVE where applicable.

## Scope

All code in this repository, including vendored dependencies as built by this project.
A written threat model is planned for the 1.0 release. Until then, see the
[security properties](docs/DEPLOYMENT.md#security-properties) of the HTTP server and what a
reverse proxy in front of it must enforce.
