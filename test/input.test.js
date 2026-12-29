import assert from "node:assert/strict";
import { test } from "node:test";
import language from "tree-sitter-sh";
import { assertCstRange, cstFingerprint } from "./support/cst.js";
import {
  assertIncrementalEqualsFresh,
  createParser,
  lines,
  runParse,
  writeSource,
} from "./support/parser.js";

test("invalid UTF-8 triggers recovery at token boundaries and inside tokens", () => {
  for (const [prefix, suffix] of [
    ["", ""],
    [": a", "b\n"],
    [": 'a", "b'\n"],
    [': "a', 'b"\n'],
    [": \\", "\n"],
    ["# a", "b\n"],
    ["cat <<E\na", "b\nE\n"],
  ]) {
    const bytes = Buffer.concat([
      Buffer.from(prefix),
      Buffer.from([0xff]),
      Buffer.from(suffix),
    ]);
    const result = runParse({
      source: writeSource("invalid-utf8", bytes),
      mode: "recovery",
    });
    assert.equal(result.status, 1, result.output);
  }
});

test("C parsing conditions preserve UTF-8 source independently of the process locale", (t) => {
  const originalLocale = process.env.LC_ALL;
  t.after(() => {
    if (originalLocale === undefined) delete process.env.LC_ALL;
    else process.env.LC_ALL = originalLocale;
  });
  for (const { name, source, recovery } of [
    {
      name: "ASCII names with UTF-8 words, patterns and a quoted delimiter",
      source: lines(
        "A_1=é",
        'printf "$A_1" "$é" [é] [[:alpha:]]',
        "cat <<'é😀'",
        "body",
        "é😀",
      ),
      recovery: false,
    },
    {
      name: "a non-ASCII parameter name in an ordinary word",
      source: `printf \${é}\n`,
      recovery: true,
    },
  ]) {
    const path = writeSource(name, source);
    let baseline;
    for (const locale of ["C", "C.UTF-8"]) {
      process.env.LC_ALL = locale;
      const description = `${name}: ${locale}`;
      const actual = runParse({
        description,
        mode: recovery ? "recovery" : "valid",
        source: path,
      });
      assert.equal(actual.recovery, recovery, description);
      const fingerprint = cstFingerprint(actual.output);
      baseline ??= fingerprint;
      assert.equal(fingerprint, baseline, description);
    }
  }
});

test("sh: only the initial BOM is omitted and original byte ranges survive edits", () => {
  const initial = writeSource("without-bom", "printf é\n");
  for (const [name, prefix, range, spelling] of [
    ["initial", "\ufeff", "0:3-0:9", "printf"],
    ["second", "\ufeff\ufeff", "0:3-0:12", "\ufeffprintf"],
    ["after-continuation", "\\\n\ufeff", "1:0-1:9", "\ufeffprintf"],
    ["before-continuation", "\ufeff\\\n", "1:0-1:6", "printf"],
  ]) {
    const source = writeSource(`${name}-bom`, `${prefix}printf é\n`);
    for (const output of assertIncrementalEqualsFresh(initial, source, name, {
      byte: 0,
      deleteBytes: 0,
      insert: prefix,
    })) {
      assertCstRange(output, range, `literal \`${spelling}\``);
    }
    assertIncrementalEqualsFresh(source, initial, `${name} remove`, {
      byte: 0,
      deleteBytes: Buffer.byteLength(prefix),
      insert: "",
    });
  }
});

test("isolated UTF-16 surrogates trigger recovery while U+FFFD is ordinary text", () => {
  const parser = createParser(language);
  for (const [value, hasError] of [
    ["\ud800", true],
    ["\udfff", true],
    ["\ufffd", false],
  ]) {
    const source = `echo "a${value}b"\n`;
    assert.equal(
      parser.parse(source).rootNode.hasError,
      hasError,
      JSON.stringify(source),
    );
  }
});

test("a UTF-16 buffer boundary inside a character preserves one quoted text run", () => {
  const parser = createParser(language);
  const source = 'echo "a😀b"\n';
  const index = source.indexOf("😀");
  const root = parser.parse(source, null, { bufferSize: index + 2 }).rootNode;
  assert.equal(root.hasError, false, source);
  assert.equal(root.descendantForIndex(index).text, "a😀b", source);
});
