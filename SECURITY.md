# Security Policy

## Supported Versions

Only the latest `main` branch of **NoExcuse-QC (QueueCut)** (and the latest stable [NoExcuse-FG](https://github.com/versodv/noexcuse-fg) release shipping it) receives security updates.

| Version | Supported |
| ------- | --------- |
| `main` (Latest) | Yes |
| Older commits / builds | No |

## Reporting a Vulnerability

Please **do not** report security vulnerabilities through public GitHub issues or discussions.

Instead, report them privately using GitHub's **Private Vulnerability Reporting**:

- [Report a vulnerability](https://github.com/versodv/NoExcuse-QC/security/advisories/new)

When submitting a report, please include:

- Affected commit hash (or NoExcuse-FG release version), GPU model, and Windows version
- Clear reproduction steps or a minimal proof of concept
- Expected impact (for example: memory corruption, unsafe inline detour/hooking behavior, or privilege/process boundary issues)

As a solo developer, I aim to acknowledge reports within a few days, validate the issue, and coordinate a fix before public disclosure.

## Scope

### In Scope
- `NoExcuse-QC` C++ headers, pacing logic, and synchronization primitives (`include/`)
- Win32 x64 inline detour engine for Reflex and Streamline PCL hooks (`noexcuse_reflex_hook.h`)
- Passive `IAmdExtAntiLagApi` observer and DX12 `ID3D12Fence` watcher
- Memory safety and thread-safety issues in QueueCut components

### Out of Scope
- **Anti-Cheat bans or detections:** NoExcuse-QC and NoExcuse-FG are strictly for single-player games. Runtime hooks and inline detours can trigger anti-cheat systems.
- **Third-party or sibling projects:** report issues in [NoExcuse Launcher](https://github.com/versodv/noexcuse-launcher), [NoExcuse-FG](https://github.com/versodv/noexcuse-fg), [NoExcuse-SR](https://github.com/versodv/noexcuse-sr), OptiScaler / `fakenvapi`, or GPU drivers to their respective repositories or vendors.
