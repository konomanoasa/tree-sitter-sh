# tree-sitter-sh

[![CI](https://github.com/konomanoasa/tree-sitter-sh/actions/workflows/ci.yaml/badge.svg)](https://github.com/konomanoasa/tree-sitter-sh/actions/workflows/ci.yaml)
[![crates.io](https://img.shields.io/crates/v/tree-sitter-sh?color=ea7233)](https://crates.io/crates/tree-sitter-sh)
[![npm](https://img.shields.io/npm/v/tree-sitter-sh?color=ea7233)](https://www.npmjs.com/package/tree-sitter-sh)
[![pkg.go.dev](https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fpkg.go.dev%2Fv1%2Fmodule%2Fgithub.com%2Fkonomanoasa%2Ftree-sitter-sh&query=%24.version&label=pkg.go.dev&color=ea7233)](https://pkg.go.dev/github.com/konomanoasa/tree-sitter-sh/bindings/go)
[![PyPI](https://img.shields.io/pypi/v/tree-sitter-sh?color=ea7233)](https://pypi.org/project/tree-sitter-sh/)
[![Swift Package Index](https://img.shields.io/github/v/tag/konomanoasa/tree-sitter-sh?sort=semver&label=swift%20package%20index&color=ea7233)](https://swiftpackageindex.com/konomanoasa/tree-sitter-sh)
[![Wasm](https://img.shields.io/github/v/release/konomanoasa/tree-sitter-sh?label=wasm&color=ea7233)](https://github.com/konomanoasa/tree-sitter-sh/releases/latest)

[Tree-sitter](https://tree-sitter.github.io/tree-sitter/) grammar for
the POSIX.1-2024 Shell Command Language.

This grammar was written from scratch.

## Installation

```sh
npm install tree-sitter-sh
```

## Parsing Policy

[Parsing Policy](PARSING_POLICY.md)

## Development

```sh
npm ci
npm test
```

## Specification

[POSIX.1-2024 Shell Command Language](https://pubs.opengroup.org/onlinepubs/9799919799.2024edition/utilities/V3_chap02.html)

## License

[MIT](LICENSE)
