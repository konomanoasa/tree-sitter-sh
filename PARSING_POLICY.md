# Parsing Policy

Syntax follows the mandatory shell syntax in [POSIX.1-2024](https://pubs.opengroup.org/onlinepubs/9799919799.2024edition/utilities/V3_chap02.html),
with [dash 0.5.13.6](https://manpages.debian.org/experimental/dash/dash.1.en.html) as the reference where POSIX leaves the syntax open.

These commands are parsed without changing how subsequent source is parsed.

| Command            | Effects not applied                 |
| ------------------ | ----------------------------------- |
| `alias`, `unalias` | Alias substitution and definitions. |
