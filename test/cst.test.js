import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { test } from "node:test";
import language from "tree-sitter-sh";
import nodeTypes from "../src/node-types.json" with { type: "json" };
import {
  assertCstDirectChildRange,
  assertCstSourceContract,
  assertSameLogicalProjection,
  continuationManifest,
  cstFingerprint,
  logicalProjection,
  namedStructure,
  parseCst,
} from "./support/cst.js";
import {
  assertRepeatedColdParse,
  createParser,
  parseValidCst,
  writeSource,
} from "./support/parser.js";

const directory = path.resolve(import.meta.dirname, "corpus");
const header = "==================\n";
const separator = "\n---\n";

function corpusCases() {
  return fs
    .readdirSync(directory)
    .sort()
    .flatMap((file) => {
      const parts = fs
        .readFileSync(path.join(directory, file), "utf8")
        .split(header);
      assert.equal(parts.shift(), "", file);
      assert.equal(parts.length % 2, 0, file);
      const cases = [];
      for (let index = 0; index < parts.length; index += 2) {
        const [name, ...attributes] = parts[index].trimEnd().split("\n");
        assert.ok(
          attributes.every(
            (attribute) => attribute === ":cst" || attribute === ":error",
          ),
          name,
        );
        const end = parts[index + 1].lastIndexOf(separator);
        assert.notEqual(end, -1, name);
        cases.push({
          name: `${file}: ${name}`,
          source: parts[index + 1].slice(0, end),
          mode: attributes.includes(":error") ? "recovery" : "valid",
        });
      }
      return cases;
    });
}

const continuation = "line_continuation";

for (const { name, source, mode } of corpusCases()) {
  test(`sh: ${name} preserves source and repeats deterministically`, () => {
    assertRepeatedColdParse(mode, writeSource(name, source), name);
  });
}

test("CST projection preserves punctuation, fields, hierarchy and cardinality", () => {
  const source = [
    "0:0 - 0:3   program",
    "0:0 - 0:3     body: list",
    "0:0 - 0:1       word `a`",
    '0:1 - 0:2       ";"',
    "0:2 - 0:3       word `b`",
  ].join("\n");
  assert.equal(
    namedStructure(source, true),
    "(program body: (list (word) (word)))",
  );
  assert.equal(namedStructure(source, false), "(program (list (word) (word)))");
  for (const changed of [
    source.replace('";"', '"&"'),
    source.replace("body: list", "commands: list"),
    source.replace("       word `b`", "     word `b`"),
    `${source}\n0:2 - 0:3       word`,
  ]) {
    assert.notEqual(logicalProjection(changed), logicalProjection(source));
    assert.notEqual(cstFingerprint(changed), cstFingerprint(source));
  }
  assert.equal(
    logicalProjection(source.replace("word `a`", "word")),
    logicalProjection(source),
  );
});

test("CST fingerprints preserve individual continuation ranges and order without ownership", () => {
  const root = "0:0 - 2:3   program";
  const word = "0:0 - 2:3     word";
  const first = `0:3 - 0:4       ${continuation}`;
  const second = `1:0 - 1:1       ${continuation}`;
  const source = [root, word, first, second].join("\n");
  const expected = cstFingerprint(source);
  assert.equal(namedStructure(source, true), "(program (word))");
  assert.equal(
    cstFingerprint(
      [root, word, first.replace("       ", "     leading: "), second].join(
        "\n",
      ),
    ),
    expected,
  );
  assert.equal(
    logicalProjection(source),
    logicalProjection([root, word].join("\n")),
  );
  assert.deepEqual(continuationManifest(source), ["0:3-0:4", "1:0-1:1"]);
  for (const changed of [
    [root, word, first],
    [root, word, first, first, second],
    [root, word, second, first],
    [root, word, first, second.replace("1:1", "1:2")],
    [root.replace("2:3", "3:0"), word, first, second],
  ])
    assert.notEqual(cstFingerprint(changed.join("\n")), expected);
});

test("CST parsing ignores multiline source display fragments", () => {
  const output = [
    "0:0 - 2:0   program",
    "0:0 - 1:1     single_quote_content `a",
    "1:0 - 1:1       `b`",
  ].join("\n");
  assert.deepEqual(
    parseCst(output).map(({ content }) => content),
    ["program", "single_quote_content `a"],
  );
});

test("CST projection retains text containing Unicode line and paragraph separators", () => {
  const output = [
    "0:0 - 0:9   program",
    "0:0 - 0:9     word: literal `a\u2028b\u2029c`",
  ].join("\n");
  assert.deepEqual(
    parseCst(output).map(({ content, range }) => [content, range]),
    [
      ["program", "0:0-0:9"],
      ["word: literal `a\u2028b\u2029c`", "0:0-0:9"],
    ],
  );
  assert.deepEqual(JSON.parse(logicalProjection(output)), [
    [0, null, "program", false],
    [2, "word", "literal", false],
  ]);
});

test("CST projection distinguishes recovery markers from literal bullets", () => {
  const output = ["0:0 - 0:3   program", "0:0 - 0:3     literal `•`"].join(
    "\n",
  );
  assert.deepEqual(JSON.parse(logicalProjection(output)), [
    [0, null, "program", false],
    [2, null, "literal", false],
  ]);
  assert.deepEqual(
    JSON.parse(
      logicalProjection(output.replace("     literal `•`", "    •ERROR")),
    ),
    [
      [0, null, "program", false],
      [2, null, "ERROR", true],
    ],
  );
});

test("lexical nodes expose only real one-byte continuation children", () => {
  const source = "foo\\\nbar";
  const output = [
    "0:0 - 1:3   program",
    "0:0 - 1:3     literal",
    `0:3 - 0:4       ${continuation}`,
  ].join("\n");
  assertCstSourceContract(output, source);
  for (const changed of [
    output.replace("0:3 - 0:4", "0:3 - 1:0"),
    `0:2 - 0:3     "'"`,
    `${output}\n0:3 - 0:4       ${continuation}`,
    `${output}\n0:0 - 0:3       literal`,
    `${output}\n0:4 - 1:0       "\\n"`,
    `${output}\n0:3 - 0:4         literal`,
  ])
    assert.throws(() => assertCstSourceContract(changed, source));
  assert.throws(() => assertCstSourceContract(output, "foo\\xbar"));
});

test("source contracts use UTF-8 byte coordinates", () => {
  assertCstSourceContract(
    [
      "0:0 - 1:2   program",
      "0:0 - 1:2     literal",
      `0:6 - 0:7       ${continuation}`,
    ].join("\n"),
    "é🙂\\\né",
  );
});

test("anonymous punctuation retains exact source", () => {
  assertCstSourceContract(
    ["0:0 - 0:1   program", '0:0 - 0:1     "\\`"'].join("\n"),
    "`",
  );
  const output = [
    "0:0 - 0:8   program",
    '0:0 - 0:1     "$"',
    `0:1 - 0:2     "'"`,
    `0:2 - 0:3     "'"`,
    '0:3 - 0:4     "$"',
    '0:4 - 0:5     "{"',
    "0:5 - 0:7     special_parameter",
    '0:7 - 0:8     "}"',
  ].join("\n");
  const source = `$''\${00}`;
  assertCstSourceContract(output, source);
  for (const changed of [
    output.replace("0:0 - 0:1", "0:0 - 0:2"),
    output.replace('"{"', '"("'),
  ])
    assert.throws(() => assertCstSourceContract(changed, source));
});

test("sh: public fields retain optional roots and singular source owners", () => {
  for (const { type, field, required, types } of [
    {
      type: "program",
      field: "commands",
      required: false,
      types: ["complete_commands"],
    },
    {
      type: "command",
      field: "body",
      required: true,
      types: ["compound_command", "function_definition", "simple_command"],
    },
    {
      type: "command",
      field: "redirects",
      required: false,
      types: ["redirect_list"],
    },
    {
      type: "function_body",
      field: "body",
      required: true,
      types: ["compound_command"],
    },
    {
      type: "function_body",
      field: "redirects",
      required: false,
      types: ["redirect_list"],
    },
    { type: "here_end", field: "word", required: true, types: ["word"] },
    {
      type: "here_document",
      field: "body",
      required: false,
      types: ["here_document_body", "quoted_here_document_body"],
    },
    {
      type: "here_document",
      field: "end",
      required: false,
      types: ["here_document_end"],
    },
    {
      type: "parameter_expansion",
      field: "parameter",
      required: true,
      types: ["positional_parameter", "special_parameter", "variable_name"],
    },
  ]) {
    const node = nodeTypes.find((node) => node.named && node.type === type);
    assert.ok(node, type);
    assert.ok(node.fields, type);
    assert.deepEqual(
      node.fields[field],
      {
        multiple: false,
        required,
        types: types.map((type) => ({ type, named: true })),
      },
      `${type}.${field}`,
    );
  }
});

test("sh: pattern bracket ranges require one start and one end", () => {
  const range = nodeTypes.find(
    ({ type, named }) => named && type === "pattern_bracket_range_source",
  );
  assert.ok(range);
  assert.ok(range.fields);
  for (const field of ["start", "end"]) {
    assert.equal(range.fields[field].required, true, field);
    assert.equal(range.fields[field].multiple, false, field);
  }
});

test("sh: a field name finds a direct child of its owner and nothing below it", () => {
  const parser = createParser(language);
  for (const { source, owners } of [
    {
      source: "{ a;\n}\n",
      owners: {
        compound_list: { terminator: ";\n", operator: null, linebreak: null },
        separator: { operator: ";", linebreak: "\n" },
      },
    },
    {
      source: "{ a\n}\n",
      owners: {
        compound_list: { terminator: "\n", newlines: null },
        separator: { newlines: "\n" },
      },
    },
    {
      source: "export a=b >f\n",
      owners: {
        simple_command: { suffix: " a=b >f", word: null, redirect: null },
        cmd_suffix: { word: "a=b", redirect: ">f" },
      },
    },
    {
      source: "command a b\n",
      owners: {
        simple_command: { suffix: " a b", word: null },
        cmd_suffix: { word: "a" },
      },
    },
    {
      source: "cat <<-E\n\tE\n",
      owners: {
        io_here: { end: "E", word: null },
        here_end: { word: "E" },
      },
    },
    {
      source: "a <<E # c\nE\nb\n",
      owners: {
        newline_list: { comment: null, line_end: null, document: null },
        here_document_sequence: {
          comment: "# c",
          line_end: "\n",
          document: "E\n",
        },
      },
    },
    {
      source: `: \${x#[]-a]}\n`,
      owners: {
        pattern_bracket_source: { members: "]-a", member: null },
        pattern_bracket_members_source: {
          member: "]-a",
          start: null,
          operator: null,
          end: null,
        },
        pattern_bracket_range_source: { start: "]", operator: "-", end: "a" },
      },
    },
    {
      source: "case x in []-a]) :;; esac\n",
      owners: {
        pattern_bracket_members_source: {
          member: "]-a",
          start: null,
          operator: null,
          end: null,
        },
      },
    },
  ]) {
    const root = parser.parse(source).rootNode;
    assert.equal(root.hasError, false, source);
    for (const [type, fields] of Object.entries(owners)) {
      const [owner] = root.descendantsOfType(type);
      for (const [field, expected] of Object.entries(fields)) {
        assert.equal(
          owner.childForFieldName(field)?.text ?? null,
          expected,
          `${JSON.stringify(source)}: ${type}.${field}`,
        );
      }
    }
  }
});

test("sh: CST helpers preserve hierarchy across coordinate widths", () => {
  const caseContents = "case x in a) :;; b) :;& c) :; esac\n";
  for (const [name, contents, layout, rootRange, commandsRange] of [
    ["two-digit-row", caseContents, " \\\n", "0:0-10:0", "0:0-9:4"],
    [
      "three-digit-row",
      caseContents,
      " \\\n".repeat(11),
      "0:0-100:0",
      "0:0-99:4",
    ],
    [
      "mixed-coordinate-widths",
      "x=1 y=2 : z > out 2> err\n",
      " \\\n\t\\\n ",
      "0:0-15:0",
      "0:0-14:4",
    ],
  ]) {
    const logical = parseValidCst(writeSource(`${name}-logical`, contents));
    const physical = parseValidCst(
      writeSource(name, contents.replaceAll(" ", layout)),
    );
    assertSameLogicalProjection(name, logical, physical);
    assertCstDirectChildRange(
      physical,
      rootRange,
      "program",
      commandsRange,
      "commands: complete_commands",
    );
    assert.throws(
      () =>
        assertCstDirectChildRange(
          physical,
          rootRange,
          "program",
          commandsRange,
          "command: complete_command",
        ),
      /directly under program/,
    );
  }
});
