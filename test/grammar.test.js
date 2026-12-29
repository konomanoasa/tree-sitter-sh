import assert from "node:assert/strict";
import { test } from "node:test";
import language from "tree-sitter-sh";
import {
  assertContains,
  assertCstDirectChildRange,
  assertCstRange,
  assertNodeCount,
  assertNotContains,
  assertOccurrenceCount,
  assertSameLogicalProjection,
  continuationManifest,
  hasRecovery,
  lineContinuationManifest,
  namedStructure,
  nodeIdentity,
  parseCst,
  sourceByteOffset,
  sourceNodes,
  sourcePoint,
} from "./support/cst.js";
import {
  assertIncrementalEqualsFresh,
  assertRepeatedColdParse,
  assertValid,
  createParser,
  lines,
  parseRecovery,
  parseRecoveryAfterEdits,
  parseValidCst,
  runParse,
  runQuery,
  writeSource,
} from "./support/parser.js";

function assertLineContinuationManifest(
  name,
  physicalSource,
  logicalSource,
  expected,
) {
  const physicalOutput = parseValidCst(physicalSource, `${name} physical`);
  const logicalOutput = parseValidCst(logicalSource, `${name} logical`);
  const actual = lineContinuationManifest(runQuery(physicalSource));
  assert.deepEqual(continuationManifest(physicalOutput), actual);
  assert.deepEqual(actual, expected, `${name}: continuation ranges differ`);
  assertSameLogicalProjection(name, logicalOutput, physicalOutput);
}

const continuationFixtures = [
  {
    name: "command name",
    marked: "pri§ntf value\n",
    expectedNodes: [{ type: "literal", spelling: "printf" }],
  },
  {
    name: "argument",
    marked: "printf foo§bar\n",
    expectedNodes: [{ type: "literal", spelling: "foobar" }],
  },
  {
    name: "Unicode argument",
    marked: "printf é§🙂a§bc\n",
    expectedNodes: [{ type: "literal", spelling: "é🙂abc" }],
  },
  {
    name: "bullet in argument",
    marked: "printf a§•§b\n",
    expectedNodes: [{ type: "literal", spelling: "a•b" }],
  },
  {
    name: "Unicode separators in argument",
    marked: "printf a\u2028§b\u2029§c\n",
    expectedNodes: [{ type: "literal", spelling: "a\u2028b\u2029c" }],
  },
  {
    name: "Unicode separators in double quote text",
    marked: 'printf "a\u2028§b\u2029§c"\n',
    expectedNodes: [{ type: "double_quote_text", spelling: "a\u2028b\u2029c" }],
  },
  {
    name: "assignment",
    marked: "VA§R=va§lue\n",
    expectedNodes: [
      { type: "variable_name", spelling: "VAR" },
      { type: "literal", spelling: "value" },
    ],
  },
  {
    name: "reserved words",
    marked: "i§f :; th§en :; f§i\n",
    expectedNodes: [
      { type: "if_keyword", spelling: "if" },
      { type: "then_keyword", spelling: "then" },
      { type: "fi_keyword", spelling: "fi" },
    ],
  },
  {
    name: "function name",
    marked: "wor§ker() { :; }\n",
    expectedNodes: [{ type: "fname", spelling: "worker" }],
  },
  {
    name: "for name and words",
    marked: "for al§pha i§n o§ne two; d§o :; do§ne\n",
    expectedNodes: [
      { type: "name", spelling: "alpha" },
      { type: "in_keyword", spelling: "in" },
      { type: "literal", spelling: "one" },
    ],
  },
  {
    name: "control operators",
    marked: "a &§& b |§| c\n",
    expectedNodes: [
      { type: "and_if", spelling: "&&" },
      { type: "or_if", spelling: "||" },
    ],
  },
  {
    name: "case terminators",
    marked: "case x in a) : ;§; b) : ;§& esac\n",
    expectedNodes: [
      { type: "dsemi", spelling: ";;" },
      { type: "semi_and", spelling: ";&" },
    ],
  },
  {
    name: "IO number",
    marked: "printf 1§2>out\n",
    expectedNodes: [{ type: "io_number", spelling: "12" }],
  },
  {
    name: "redirection operator",
    marked: "printf >§>out\n",
    expectedNodes: [{ type: "dgreat", spelling: ">>" }],
  },
  {
    name: "redirection filename",
    marked: "printf >out§put\n",
    expectedNodes: [{ type: "literal", spelling: "output" }],
  },
  {
    name: "parameter name and operand",
    marked: ": $§{va§r:-va§lue}\n",
    expectedNodes: [
      { type: "variable_name", spelling: "var" },
      { type: "literal", spelling: "value" },
    ],
  },
  {
    name: "parameter operator",
    marked: `: \${var:§-value}\n`,
    expectedNodes: [{ type: "parameter_value_operator", spelling: ":-" }],
  },
  {
    name: "parameter length of hash",
    marked: `: \${#§#}\n`,
    expectedNodes: [
      { type: "parameter_length_operator", spelling: "#" },
      { type: "special_parameter", spelling: "#", occurrence: 1 },
    ],
  },
  {
    name: "parameter length of options",
    marked: `: \${#§-}\n`,
    expectedNodes: [
      { type: "parameter_length_operator", spelling: "#" },
      { type: "special_parameter", spelling: "-" },
    ],
  },
  {
    name: "parameter length of status",
    marked: `: \${#§?}\n`,
    expectedNodes: [
      { type: "parameter_length_operator", spelling: "#" },
      { type: "special_parameter", spelling: "?" },
    ],
  },
  {
    name: "longest prefix pattern operator",
    marked: `: \${var#§#value}\n`,
    expectedNodes: [{ type: "parameter_pattern_operator", spelling: "##" }],
  },
  {
    name: "unbraced parameter",
    marked: ": $va§r\n",
    expectedNodes: [{ type: "variable_name", spelling: "var" }],
  },
  {
    name: "zero parameter spelling",
    marked: `: \${0§0}\n`,
    expectedNodes: [{ type: "special_parameter", spelling: "00" }],
  },
  {
    name: "positional parameter",
    marked: `: \${0§1}\n`,
    expectedNodes: [{ type: "positional_parameter", spelling: "01" }],
  },
  { name: "command prefix", marked: ": $§(printf value)\n", expectedNodes: [] },
  { name: "arithmetic prefix", marked: ": $§(§(1 + 2)§)\n", expectedNodes: [] },
  {
    name: "arithmetic number",
    marked: ": $((1§23 + 4))\n",
    expectedNodes: [{ type: "arithmetic_number", spelling: "123" }],
  },
  {
    name: "arithmetic assignment operator",
    marked: ": $((value <§<= 1))\n",
    expectedNodes: [{ type: "arithmetic_operator", spelling: "<<=" }],
  },
  {
    name: "double quote text",
    marked: ': "foo§bar"\n',
    expectedNodes: [{ type: "double_quote_text", spelling: "foobar" }],
  },
  { name: "dollar quote prefix", marked: ": $§'text'\n", expectedNodes: [] },
  {
    name: "pattern character class",
    marked: ": [[:al§pha:]]\n",
    expectedNodes: [
      { type: "pattern_character_class_content_source", spelling: "alpha" },
    ],
  },
  {
    name: "tilde user",
    marked: ": ~roo§t/path\n",
    expectedNodes: [{ type: "literal", spelling: "root" }],
  },
  {
    name: "heredoc operator and delimiter",
    marked: "cat <§<§-E§OF\nbody\nEOF\n",
    expectedNodes: [
      { type: "dlessdash", spelling: "<<-" },
      { type: "here_end_text", spelling: "EOF" },
    ],
  },
  {
    name: "heredoc body and nested closing word",
    marked: "cat <<OUT\nfoo§bar\n$(cat <<'EOF'\nEO§F\n)\nOUT\n",
    expectedNodes: [
      { type: "here_document_text", spelling: "foobar" },
      { type: "here_document_end_text", spelling: "EOF", occurrence: 1 },
    ],
  },
  { name: "word separator", marked: "printf foo §bar\n", expectedNodes: [] },
  {
    name: "closed compound redirect",
    marked: "( : )§2>out\n",
    expectedNodes: [],
  },
];

function sourceVariants(marked, repeats) {
  const pieces = marked.split("§");
  const offsets = [];
  let logicalBytes = 0;
  for (const piece of pieces.slice(0, -1)) {
    logicalBytes += Buffer.byteLength(piece);
    offsets.push(logicalBytes);
  }
  const logical = pieces.join("");
  const physical = pieces.join("\\\n".repeat(repeats));
  const slashes = offsets.flatMap((offset, index) =>
    Array.from({ length: repeats }, (_, repeat) => {
      const byte = offset + 2 * (index * repeats + repeat);
      return `${sourcePoint(physical, byte)}-${sourcePoint(physical, byte + 1)}`;
    }),
  );
  const mappedRange = (start, end) => {
    const mappedStart =
      start + offsets.filter((offset) => offset <= start).length * repeats * 2;
    const mappedEnd =
      end + offsets.filter((offset) => offset < end).length * repeats * 2;
    return `${sourcePoint(physical, mappedStart)}-${sourcePoint(physical, mappedEnd)}`;
  };
  return { logical, physical, offsets, slashes, mappedRange };
}

for (const { name, marked, expectedNodes } of continuationFixtures) {
  test(`continued ${name} preserves formal CST and original byte ranges`, () => {
    const logical = writeSource(`${name}-logical`, marked.replaceAll("§", ""));
    const logicalOutput = parseValidCst(logical);
    for (const repeats of [1, 2]) {
      const variant = sourceVariants(marked, repeats);
      const physical = writeSource(
        `${name}-${repeats}-physical`,
        variant.physical,
      );
      const output = parseValidCst(physical);
      assertSameLogicalProjection(name, logicalOutput, output);
      assert.deepEqual(continuationManifest(output), variant.slashes, name);
      for (const { type, spelling, occurrence = 0 } of expectedNodes) {
        let offset = -1;
        for (let index = 0; index <= occurrence; index += 1) {
          offset = variant.logical.indexOf(spelling, offset + 1);
          assert.notEqual(offset, -1, `${name}: expected spelling is absent`);
        }
        const start = Buffer.byteLength(variant.logical.slice(0, offset));
        const end = start + Buffer.byteLength(spelling);
        assertCstRange(output, variant.mappedRange(start, end), type);
      }
      const edits = variant.offsets.map((offset, index) => ({
        byte: offset + index * repeats * 2,
        deleteBytes: 0,
        insert: "\\\n".repeat(repeats),
      }));
      assertIncrementalEqualsFresh(
        logical,
        physical,
        `${name} insert ${repeats}`,
        ...edits,
      );
      assertIncrementalEqualsFresh(
        physical,
        logical,
        `${name} delete ${repeats}`,
        ...variant.offsets.map((offset) => ({
          byte: offset,
          deleteBytes: repeats * 2,
          insert: "",
        })),
      );
    }
  });
}

for (const [name, source] of [
  ["command and redirects", "VAR=value printf é🙂 12>>output && ( : )2>file\n"],
  ["bracket ranges", "printf [a-b--] [a-c-e-g] [a-[:alpha:]] [a-[.x.]]\n"],
  ["case and function", "worker() { case ab in a|[[:alpha:]]) :;; esac; }\n"],
  ["nested expansions", `: "ab\${value:-cd}$(printf ef)$((name <<= 2))gh"\n`],
  ["arithmetic precedence", ": $((value = 0x12 + 3 * 4 < 9 ? 5 : 6))\n"],
  [
    "arithmetic source fragments",
    `: $((0x\${hex} + \${prefix}08 + \${name}123abc))\n`,
  ],
  ["backquote command", "echo `printf ab`\n"],
  ["heredoc header and body", `cat <<-END\n\tab\${value}cd\n`],
]) {
  test(`continuations at every ${name} character boundary preserve logical syntax`, () => {
    const logical = writeSource(`${name}-all-boundaries-logical`, source);
    const expected = parseValidCst(logical);
    const characters = Array.from(source);
    let byte = 0;
    for (let index = 0; index <= characters.length; index += 1) {
      const physical =
        characters.slice(0, index).join("") +
        "\\\n" +
        characters.slice(index).join("");
      const description = `${name} continuation at byte ${byte}`;
      const path = writeSource(`${name}-boundary-${index}`, physical);
      const actual = parseValidCst(path, description);
      assertSameLogicalProjection(description, expected, actual);
      assert.deepEqual(continuationManifest(actual), [
        `${sourcePoint(physical, byte)}-${sourcePoint(physical, byte + 1)}`,
      ]);
      assertIncrementalEqualsFresh(logical, path, description, {
        byte,
        deleteBytes: 0,
        insert: "\\\n",
      });
      if (index < characters.length)
        byte += Buffer.byteLength(characters[index]);
    }
  });
}

test("sh: line-continuation and comment contracts", () => {
  const syntaxPhysical = writeSource(
    "syntax-continuation-physical",
    lines('echo "$(printf x\\', ')"', "echo `printf x\\", "`"),
  );
  const syntaxLogical = writeSource(
    "syntax-continuation-logical",
    lines('echo "$(printf x)"', "echo `printf x`"),
  );
  assertLineContinuationManifest(
    "line-continuation-syntax-contract",
    syntaxPhysical,
    syntaxLogical,
    ["0:16-0:17", "2:14-2:15"],
  );

  const terminalAssignmentPhysical = writeSource(
    "terminal-assignment-physical",
    "A=\\\n",
  );
  const terminalAssignmentLogical = writeSource(
    "terminal-assignment-logical",
    "A=",
  );
  const terminalPhysicalOutput = parseValidCst(terminalAssignmentPhysical);
  const terminalLogicalOutput = parseValidCst(terminalAssignmentLogical);
  assertCstRange(terminalPhysicalOutput, "0:2-0:3", "line_continuation");
  assert.equal(continuationManifest(terminalPhysicalOutput).length, 1);
  assertSameLogicalProjection(
    "terminal-assignment-continuation",
    terminalLogicalOutput,
    terminalPhysicalOutput,
  );

  const continuedComments = writeSource(
    "continued-comments",
    lines(
      "\\",
      "# leading",
      "first && \\",
      "# operator",
      "second",
      "cat <<EOF \\",
      "# declaration",
      "body",
      "EOF",
    ),
  );
  const continuedCommentsOutput = parseValidCst(continuedComments);
  for (const [range, type] of [
    ["0:0-0:1", "line_continuation"],
    ["1:0-1:9", "comment"],
    ["2:9-2:10", "line_continuation"],
    ["3:0-3:10", "comment"],
    ["5:10-5:11", "line_continuation"],
    ["6:0-6:13", "comment: comment"],
  ]) {
    assertCstRange(continuedCommentsOutput, range, type);
  }
  assertNotContains(continuedCommentsOutput, "ERROR");

  const continuedCommentInitial = writeSource(
    "continued-comment-initial",
    lines("first && # comment", "second"),
  );
  const continuedCommentFinal = writeSource(
    "continued-comment-final",
    lines("first && \\", "# comment", "second"),
  );
  assertIncrementalEqualsFresh(
    continuedCommentInitial,
    continuedCommentFinal,
    "insert-comment-boundary-continuation",
    { byte: 9, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    continuedCommentFinal,
    continuedCommentInitial,
    "delete-comment-boundary-continuation",
    { byte: 9, deleteBytes: 2, insert: "" },
  );

  const commentHorizonInitial = writeSource(
    "comment-horizon-initial",
    lines("while read line; do", '  echo "$line" # note', "done < file"),
  );
  const commentHorizonFinal = writeSource(
    "comment-horizon-final",
    lines("while read line; do", '  echo "$line" # note', "don& < file"),
  );
  parseRecoveryAfterEdits(
    commentHorizonInitial,
    commentHorizonFinal,
    "comment-line-horizon-closer-loss",
    { byte: 45, deleteBytes: 1, insert: "&" },
  );
  assertIncrementalEqualsFresh(
    commentHorizonFinal,
    commentHorizonInitial,
    "comment-line-horizon-closer-return",
    { byte: 45, deleteBytes: 1, insert: "e" },
  );

  const commentChainInitial = writeSource(
    "comment-chain-initial",
    lines(
      "while read line; do",
      "  # first",
      "  # second",
      "",
      "  # third",
      "done < file",
    ),
  );
  const commentChainCloserFinal = writeSource(
    "comment-chain-closer-final",
    lines(
      "while read line; do",
      "  # first",
      "  # second",
      "",
      "  # third",
      "don& < file",
    ),
  );
  parseRecoveryAfterEdits(
    commentChainInitial,
    commentChainCloserFinal,
    "comment-chain-closer-loss",
    { byte: 55, deleteBytes: 1, insert: "&" },
  );
  parseRecoveryAfterEdits(
    commentChainCloserFinal,
    commentChainInitial,
    "comment-chain-closer-return",
    { byte: 55, deleteBytes: 1, insert: "e" },
  );

  const commentChainCommandFinal = writeSource(
    "comment-chain-command-final",
    lines(
      "while read line; do",
      "  # first",
      "  # second",
      "",
      "  : third",
      "done < file",
    ),
  );
  assertIncrementalEqualsFresh(
    commentChainInitial,
    commentChainCommandFinal,
    "comment-chain-command-start",
    { byte: 44, deleteBytes: 1, insert: ":" },
  );
  parseRecoveryAfterEdits(
    commentChainCommandFinal,
    commentChainInitial,
    "comment-chain-comment-return",
    { byte: 44, deleteBytes: 1, insert: "#" },
  );

  const trailingCommentInitial = writeSource(
    "trailing-comment-initial",
    "printf x\n",
  );
  const trailingCommentFinal = writeSource(
    "trailing-comment-final",
    "printf x\n# c",
  );
  assertIncrementalEqualsFresh(
    trailingCommentInitial,
    trailingCommentFinal,
    "append-trailing-comment-at-input-end",
    { byte: 9, deleteBytes: 0, insert: "# c" },
  );
  assertIncrementalEqualsFresh(
    trailingCommentFinal,
    trailingCommentInitial,
    "delete-trailing-comment-at-input-end",
    { byte: 9, deleteBytes: 3, insert: "" },
  );
});

for (const { name, source, expected, continuations } of [
  {
    name: "a continuation before the closers stays in the command-substitution reading",
    source: '\n: "$((1 +\\\n))"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (command_substitution
      (command_substitution_body (complete_commands (complete_command (list (and_or
      (pipeline (pipe_sequence (command (compound_command (subshell (compound_list
      (term (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (literal))))))))))))))))))))))))))))))))
      (linebreak (newline_list)))`,
    continuations: ["1:9-1:10"],
  },
  {
    name: "assignment-only commands retain command boundaries",
    source: "\nA=one; B=two\nC=three && D=four\nE=five\\\n\nnext\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command prefix:
      (cmd_prefix assignment: (assignment_word name: (variable_name) value:
      (assignment_value (literal))))))))) separator: (separator_op) and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command prefix: (cmd_prefix assignment: (assignment_word name:
      (variable_name) value: (assignment_value (literal))))))))))) separator:
      (newline_list) command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command prefix: (cmd_prefix assignment: (assignment_word name:
      (variable_name) value: (assignment_value (literal)))))))) operator: (and_if)
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command prefix: (cmd_prefix assignment: (assignment_word name:
      (variable_name) value: (assignment_value (literal))))))))))) separator:
      (newline_list) command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command prefix: (cmd_prefix assignment: (assignment_word name:
      (variable_name) value: (assignment_value (literal))))))))))) separator:
      (newline_list) command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))))))) trailing:
      (linebreak (newline_list)))`,
    continuations: ["3:6-3:7"],
  },
  {
    name: "a blank-led continuation run after an assignment reaches the end of input",
    source: "\na=b \\\n\n\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command prefix:
      (cmd_prefix assignment: (assignment_word name: (variable_name) value:
      (assignment_value (literal)))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:4-1:5"],
  },
  {
    name: "a removed newline before a backquote command preserves its body",
    source: "\nprintf `\\\ncommand`\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix word: (word
      (backquote_substitution body: (backquote_substitution_body (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))))))))))))))))))))))) trailing: (linebreak
      (newline_list)))`,
    continuations: ["1:8-1:9"],
  },
  {
    name: "backquote substitution closers retain boundary escaped newlines",
    source: "\necho `printf x\\\n`\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (literal))))))))))))))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:14-1:15"],
  },
  {
    name: "a word continuation ends before a nested backquote closer",
    source: "\n: `: \\`x\\\n\\``\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))))))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:8-1:9"],
  },
  {
    name: "encoded backquote continuations preserve command layout",
    source: "\n: `: \\\\\n \n`\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))))) (linebreak (newline_list)))))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:6-1:7"],
  },
  {
    name: "encoded continuations preserve I/O numbers before redirection operators",
    source: "\n: `: 2\\\\\n>out`\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (io_redirect (io_number) (io_file (filename (word
      (literal)))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:7-1:8"],
  },
  {
    name: "quoted ancestors remove continuations at inner command boundaries",
    source: '\n: "`: \\`: \\\\\\\\\\\\\\\n :\\``"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (escaped_character)) (word
      (literal)))))))))))))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:16-1:17"],
  },
  {
    name: "continuations before case in preserve the selector",
    source: "\ncase x\\\n\\\n in x) :;; esac\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command
      (case_clause (case_keyword) (word (literal)) (in (in_keyword)) (case_list
      (case_item (pattern_list (word (literal))) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))) (dsemi))) (esac_keyword)))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:6-1:7", "2:0-2:1"],
  },
  {
    name: "case continuations preserve logical separators and inter-item layout",
    source:
      "\ncase x in x)echo \\\ny;;esac\ncase\\\n x in esac\ncase x in x):;;\\\n y):;& z):;;esac\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command
      (case_clause (case_keyword) (word (literal)) (in (in_keyword)) (case_list
      (case_item (pattern_list (word (literal))) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word (literal)))
      (cmd_suffix (word (literal)))))))))) (dsemi))) (esac_keyword)))))))))
      (newline_list) (complete_command (list (and_or (pipeline (pipe_sequence
      (command (compound_command (case_clause (case_keyword) (word (literal)) (in
      (in_keyword)) (esac_keyword))))))))) (newline_list) (complete_command (list
      (and_or (pipeline (pipe_sequence (command (compound_command (case_clause
      (case_keyword) (word (literal)) (in (in_keyword)) (case_list (case_item
      (pattern_list (word (literal))) (compound_list (term (and_or (pipeline
      (pipe_sequence (command (simple_command (cmd_name (word (literal))))))))))
      (dsemi)) (case_item (pattern_list (word (literal))) (compound_list (term
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))) (semi_and)) (case_item (pattern_list (word (literal)))
      (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal)))))))))) (dsemi)))
      (esac_keyword)))))))))) (linebreak (newline_list)))`,
    continuations: ["1:17-1:18", "3:4-3:5", "5:15-5:16"],
  },
  {
    name: "case reserved-word separators retain alternating continuations",
    source: "\ncase value \\\n \\\n in x) :;; esac\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (case_clause (case_keyword) word: (word (literal)) in: (in (in_keyword))
      items: (case_list item: (case_item patterns: (pattern_list alternative: (word
      (literal))) body: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal)))))))))) terminator: (dsemi)))
      (esac_keyword)))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:11-1:12", "2:1-2:2"],
  },
  {
    name: "blank-leading case continuations preserve the selector",
    source: "\ncase x \\\n\\\nin x) :;; esac\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command
      (case_clause (case_keyword) (word (literal)) (in (in_keyword)) (case_list
      (case_item (pattern_list (word (literal))) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))) (dsemi))) (esac_keyword)))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:7-1:8", "2:0-2:1"],
  },
  {
    name: "continuations after an empty item precede esac",
    source: "\ncase x in a)\\\n\\\nesac\ncase y in b)\\\n;; esac\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command
      (case_clause (case_keyword) (word (literal)) (in (in_keyword)) (case_list_ns
      (case_item_ns (pattern_list (word (literal))))) (esac_keyword)))))))))
      (newline_list) (complete_command (list (and_or (pipeline (pipe_sequence
      (command (compound_command (case_clause (case_keyword) (word (literal)) (in
      (in_keyword)) (case_list (case_item (pattern_list (word (literal))) (dsemi)))
      (esac_keyword)))))))))) (linebreak (newline_list)))`,
    continuations: ["1:12-1:13", "2:0-2:1", "4:12-4:13"],
  },
  {
    name: "case pattern alternatives retain boundary escaped newlines",
    source: "\ncase value in\n  first\\\n  | second) : ;;\nesac\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (case_clause (case_keyword) word: (word (literal)) in: (in (in_keyword))
      (linebreak (newline_list)) items: (case_list item: (case_item patterns:
      (pattern_list alternative: (word (literal)) alternative: (word (literal))) body:
      (compound_list body: (term and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))))) terminator: (dsemi) (linebreak (newline_list))))
      (esac_keyword)))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["2:7-2:8"],
  },
  {
    name: "case patterns preserve connector and closing-parenthesis continuations",
    source: "\ncase x in\n  a  \\\n \\\n| b  \\\n \\\n) :;;\nesac\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (case_clause (case_keyword) word: (word (literal)) in: (in (in_keyword))
      (linebreak (newline_list)) items: (case_list item: (case_item patterns:
      (pattern_list alternative: (word (literal)) alternative: (word (literal))) body:
      (compound_list body: (term and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))))) terminator: (dsemi) (linebreak (newline_list))))
      (esac_keyword)))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["2:5-2:6", "3:1-3:2", "4:5-4:6", "5:1-5:2"],
  },
  {
    name: "continuations between a pattern and its closing parenthesis stay layout",
    source: "\ncase x in a\\\n) :;; (b\\\n \\\n) :;; c\\\n|d\\\n) :;; esac\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command
      (case_clause (case_keyword) (word (literal)) (in (in_keyword)) (case_list
      (case_item (pattern_list (word (literal))) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))) (dsemi)) (case_item (pattern_list (word (literal)))
      (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal)))))))))) (dsemi)) (case_item
      (pattern_list (word (literal)) (word (literal))) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))) (dsemi))) (esac_keyword)))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:11-1:12", "2:8-2:9", "3:1-3:2", "4:7-4:8", "5:2-5:3"],
  },
  {
    name: "dollar command substitution closers retain boundary escaped newlines",
    source: "\necho $(printf x\\\n)\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (command_substitution
      (command_substitution_body (complete_commands (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word (literal)))
      (cmd_suffix (word (literal))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:15-1:16"],
  },
  {
    name: "a continuation before a substitution closer stays layout",
    source: "\nx=$( a\\\n)\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_prefix
      (assignment_word (variable_name) (assignment_value (command_substitution
      (command_substitution_body (complete_commands (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal)))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:6-1:7"],
  },
  {
    name: "comments can follow a continued connecting operator",
    source: "\nfirst &&\\\n# continued comment\nsecond\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))))))) (and_if) (linebreak (newline_list (comment
      (comment_text)))) (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:8-1:9"],
  },
  {
    name: "a hash after a removed newline starts a comment at a token boundary",
    source: "\nprintf value \\\n# continued comment\nafter\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (literal)))))))))) (newline_list (comment
      (comment_text))) (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_name (word (literal))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:13-1:14"],
  },
  {
    name: "line continuation exposes a comment at each command-start boundary",
    source:
      "\n\\\n# program start\nfirst;\\\n# after semicolon\nsecond &\\\n# after ampersand\n(\n  \\\n# after left parenthesis\n  inside\n)\n",
    expected: `(program (linebreak (newline_list (comment (comment_text))))
      (complete_commands (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_name (word (literal))))))))) (separator_op))
      (newline_list (comment (comment_text))) (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator_op)) (newline_list (comment (comment_text)))
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (compound_command (subshell (compound_list (linebreak (newline_list (comment
      (comment_text)))) (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator
      (newline_list)))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:0-1:1", "3:6-3:7", "5:8-5:9", "8:2-8:3"],
  },
  {
    name: "continuation runs before comment lines stay layout",
    source:
      "\n\\\n\\\n# leading\necho;\\\n# after a separator\necho &\\\n\\\n# after an ampersand\necho\n\\\n\\\n# after a newline\n",
    expected: `(program (linebreak (newline_list (comment (comment_text))))
      (complete_commands (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_name (word (literal))))))))) (separator_op))
      (newline_list (comment (comment_text))) (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator_op)) (newline_list (comment (comment_text)))
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))))) (linebreak (newline_list
      (comment (comment_text)))))`,
    continuations: [
      "1:0-1:1",
      "2:0-2:1",
      "4:5-4:6",
      "6:6-6:7",
      "7:0-7:1",
      "10:0-10:1",
      "11:0-11:1",
    ],
  },
  {
    name: "an EOF comment can follow a removed newline",
    source: "\nprintf value \\\n# comment at EOF",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (literal))))))))))) (comment
      (comment_text)))`,
    continuations: ["1:13-1:14"],
  },
  {
    name: "here-document read-time continuations precede inner comment recognition",
    source: "\ncat <<OUT\n$( : # hello\\\n) ; <<IN ignored\n)\nOUT\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (io_redirect (io_here (dless) (here_end (word (here_end_text)))))))))))))) (linebreak (newline_list (here_document_sequence
      (here_document_line_end) (here_document (here_document_body
      (command_substitution (command_substitution_body (complete_commands
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))))) (linebreak (newline_list
      (comment (comment_text))))))) (here_document_end
      (here_document_end_text)))))))`,
    continuations: ["2:12-2:13"],
  },
  {
    name: "quoted backquotes expose continued comments as text and physical pairs",
    source: '\n: "`: \\`: # hello\\\\\\\nworld\n\\``"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))))) (linebreak (newline_list (comment
      (comment_text))))))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:19-1:20"],
  },
  {
    name: "retained comment prefixes preserve the next logical newline",
    source: '\n: "`: \\"\\`#x\\\\\\\n\\\\\nworld\n\\`\\"`"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (linebreak (newline_list (comment
      (comment_text)))) (complete_commands (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))))) (linebreak (newline_list))))))))))))))))))))))))))))
      (linebreak (newline_list)))`,
    continuations: ["1:14-1:15"],
  },
  {
    name: "retained comment prefixes remove the next physical pair",
    source: '\n: "`: \\"\\`#x\\\\\\\n\\\\\\\\\nworld\n\\`\\"`"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (linebreak (newline_list (comment
      (comment_text)))))))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:14-1:15", "2:3-2:4"],
  },
  {
    name: "retained comment prefixes can remove a bare source newline",
    source: '\n: "`: \\"\\`#x\\\\\\\n\nworld\n\\`\\"`"\n',
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (linebreak (newline_list (comment
      (comment_text)))))))))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:14-1:15"],
  },
  {
    name: "compound-command closers preserve intervening continuations",
    source: "\nif { :; }  \\\n \\\nthen :; fi\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command (if_clause
      (if_keyword) condition: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (compound_command
      (brace_group body: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))))))) terminator: (separator operator:
      (separator_op))))))))))) (then_keyword) consequence: (compound_list body:
      (term and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))))
      terminator: (separator operator: (separator_op))) (fi_keyword))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["1:11-1:12", "2:1-2:2"],
  },
  {
    name: "a continued closing layout after an elif consequence reaches the next branch",
    source:
      "\nif a; then b; elif c; then d; \\\n else e; fi\nif a; then b; elif c; then d & \\\n elif e; then f; \\\n fi\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command (if_clause
      (if_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (then_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (else_part (elif_keyword) (compound_list (term (and_or (pipeline
      (pipe_sequence (command (simple_command (cmd_name (word (literal)))))))))
      (separator (separator_op))) (then_keyword) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator (separator_op))) (else_part (else_keyword)
      (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator
      (separator_op))))) (fi_keyword))))))))) (newline_list) (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command (if_clause
      (if_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (then_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (else_part (elif_keyword) (compound_list (term (and_or (pipeline
      (pipe_sequence (command (simple_command (cmd_name (word (literal)))))))))
      (separator (separator_op))) (then_keyword) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator (separator_op))) (else_part (elif_keyword)
      (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (then_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator
      (separator_op))))) (fi_keyword)))))))))) (linebreak (newline_list)))`,
    continuations: ["1:30-1:31", "3:31-3:32", "4:17-4:18"],
  },
  {
    name: "a continuation before a blank line keeps a consequence closer reachable",
    source: "\nif true; then\n  echo hi \\\n\nfi\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command (if_clause
      (if_keyword) condition: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))))))) terminator: (separator operator:
      (separator_op))) (then_keyword) consequence: (compound_list leading:
      (linebreak (newline_list)) body: (term and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix word: (word (literal)))))))))
      terminator: (separator newlines: (newline_list))) (fi_keyword))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["2:10-2:11"],
  },
  {
    name: "a continuation between a function header and body remains layout",
    source: "\nlong_function()\\\n{\n  :\n}\nlong_function\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (function_definition name:
      (fname) body: (function_body body: (compound_command (brace_group body:
      (compound_list leading: (linebreak (newline_list)) body: (term and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))))) terminator:
      (separator newlines: (newline_list))))))))))))) separator: (newline_list)
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:15-1:16"],
  },
  {
    name: "brace compound lists preserve continued operators and final separators",
    source: "\nholder() {\n  first && \\\nsecond\n  third | \\\n  fourth;\n}\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (function_definition name:
      (fname) body: (function_body body: (compound_command (brace_group body:
      (compound_list leading: (linebreak (newline_list)) body: (term and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))) operator: (and_if)
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal)))))))) separator: (separator
      newlines: (newline_list)) and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))) command: (command body: (simple_command name: (cmd_name (word
      (literal))))))))) terminator: (separator operator: (separator_op) linebreak:
      (linebreak (newline_list))))))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["2:11-2:12", "4:10-4:11"],
  },
  {
    name: "group closers follow continuation-led layout lines",
    source: "\n{ a\n\\\n}\n(b\n\\\n)\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (brace_group body: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))))))) terminator: (separator newlines:
      (newline_list))))))))))) separator: (newline_list) command: (complete_command
      body: (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence
      command: (command body: (compound_command (subshell body: (compound_list
      body: (term and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence
      command: (command body: (simple_command name: (cmd_name (word
      (literal))))))))) terminator: (separator newlines: (newline_list))))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["2:0-2:1", "5:0-5:1"],
  },
  {
    name: "only unquoted bodies remove continuations before delimiter lines",
    source: "\ncat <<EOF\n\\\nEOF\ncat <<'END'\nEN\\\nD\nEND\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))
      separator: (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document end: (here_document_end
      (here_document_end_text))))) command: (complete_command body: (list and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))) suffix: (cmd_suffix
      redirect: (io_redirect body: (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))) trailing:
      (linebreak (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document body:
      (quoted_here_document_body (quoted_here_document_text)
      (quoted_here_document_text)) end: (here_document_end
      (here_document_end_text)))))))`,
    continuations: ["2:0-2:1"],
  },
  {
    name: "tab stripping preserves a nonleading tab after a continued line",
    source: "\ncat <<-AB\nA\\\n\tB\nAB\nafter\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dlessdash) end: (here_end word: (word (here_end_text))))))))))))) separator: (newline_list (here_document_sequence
      line_end: (here_document_line_end) document: (here_document body:
      (here_document_body (here_document_text)) end: (here_document_end
      (here_document_end_text))))) command: (complete_command body: (list and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))))))) trailing:
      (linebreak (newline_list)))`,
    continuations: ["2:1-2:2"],
  },
  {
    name: "ancestor continuation removal precedes nested backquote body escape classification",
    source: "\ncat <<OUT\n`cat <<IN\n\\\\\\\n \nIN\n`\nOUT\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (io_redirect (io_here (dless) (here_end (word (here_end_text)))))))))))))) (linebreak (newline_list (here_document_sequence
      (here_document_line_end) (here_document (here_document_body
      (backquote_substitution (backquote_substitution_body (complete_commands
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (io_redirect (io_here
      (dless) (here_end (word (here_end_text)))))))))))))) (linebreak (newline_list
      (here_document_sequence (here_document_line_end) (here_document
      (here_document_body (here_document_text)) (here_document_end
      (here_document_end_text))))))))) (here_document_end
      (here_document_end_text)))))))`,
    continuations: ["3:2-3:3"],
  },
  {
    name: "quoted ancestors join here-document delimiter source before later backquote folding",
    source:
      "\n: \"`: \\`cat <<'$IN'\n\\\\\\\n$IN\n\\``\"\n: \"`: \\`cat <<'\\\\\\\\$IN'\n\\\\\\\\\\\\\\\n$IN\n\\``\"\n: \"`: \\`cat <<'\\\\IN'\n\\\\\\\n\\IN\n\\``\"\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (double_quoted (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (io_redirect (io_here (dless) (here_end (word (here_end_text)))))))))))))) (linebreak (newline_list
      (here_document_sequence (here_document_line_end) (here_document
      (here_document_end (here_document_end_text))))))))))))))))))))))))))))))
      (newline_list) (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_name (word (literal))) (cmd_suffix (word
      (double_quoted (backquote_substitution (backquote_substitution_body
      (complete_commands (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_name (word (literal))) (cmd_suffix (word
      (backquote_substitution (backquote_substitution_body (complete_commands
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (io_redirect (io_here
      (dless) (here_end (word (here_end_text))))))))))))))
      (linebreak (newline_list (here_document_sequence (here_document_line_end)
      (here_document (here_document_end
      (here_document_end_text)))))))))))))))))))))))))))))) (newline_list)
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (word (double_quoted
      (backquote_substitution (backquote_substitution_body (complete_commands
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (word
      (backquote_substitution (backquote_substitution_body (complete_commands
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (io_redirect (io_here
      (dless) (here_end (word (here_end_text))))))))))))))
      (linebreak (newline_list (here_document_sequence (here_document_line_end)
      (here_document (here_document_end
      (here_document_end_text))))))))))))))))))))))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["2:2-2:3", "6:6-6:7", "10:2-10:3"],
  },
  {
    name: "a continuation after a stripped tab prevents termination at the last line",
    source: "\ncat <<-EOF\n\t\\\n\tEOF\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dlessdash) end: (here_end word: (word (here_end_text)))))))))))))) trailing: (linebreak (newline_list
      (here_document_sequence line_end: (here_document_line_end) document:
      (here_document body: (here_document_body (here_document_text)))))))`,
    continuations: ["2:1-2:2"],
  },
  {
    name: "a continuation before a here-document delimiter preserves the redirect",
    source: "\ncat <<\\\nEOF\nbody\nEOF\nafter\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))
      separator: (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document body: (here_document_body
      (here_document_text)) end: (here_document_end (here_document_end_text)))))
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:6-1:7"],
  },
  {
    name: "tab-stripping here-documents preserve continuations before delimiter words",
    source: "\ncat <<- \\\n\\\n EOF\n\tbody\n\tEOF\nafter\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dlessdash) end: (here_end word: (word (here_end_text))))))))))))) separator: (newline_list (here_document_sequence
      line_end: (here_document_line_end) document: (here_document body:
      (here_document_body (here_document_text)) end: (here_document_end
      (here_document_end_text))))) command: (complete_command body: (list and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))))))) trailing:
      (linebreak (newline_list)))`,
    continuations: ["1:8-1:9", "2:0-2:1"],
  },
  {
    name: "terminal continuations in a delimiter precede its body",
    source: "\ncat <<EOF\\\n\\\n\nbody\nEOF\nafter\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (io_redirect (io_here (dless) (here_end (word (here_end_text))))))))))))) (newline_list (here_document_sequence
      (here_document_line_end) (here_document (here_document_body
      (here_document_text)) (here_document_end (here_document_end_text)))))
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:9-1:10", "2:0-2:1"],
  },
  {
    name: "backquote continuations preserve their physical pairs and document boundaries",
    source:
      "\necho `cat <<\\\\\nEOF\nabc \\\\\n$name\nEOF\n`\necho `echo \\`cat <<\\\\\\\\\nEND\nbody\nEND\n\\``\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix word: (word
      (backquote_substitution body: (backquote_substitution_body (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text))))))))))))))
      (linebreak (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document body: (here_document_body
      (here_document_text) (parameter_expansion parameter: (variable_name))) end:
      (here_document_end (here_document_end_text))))))))))))))))) separator:
      (newline_list) command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))) suffix: (cmd_suffix word:
      (word (backquote_substitution body: (backquote_substitution_body
      (complete_commands command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))) suffix: (cmd_suffix word:
      (word (backquote_substitution body: (backquote_substitution_body
      (complete_commands command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))) suffix: (cmd_suffix
      redirect: (io_redirect body: (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))) (linebreak (newline_list (here_document_sequence
      line_end: (here_document_line_end) document: (here_document body:
      (here_document_body (here_document_text)) end: (here_document_end
      (here_document_end_text)))))))))))))))))))))))))))))) trailing: (linebreak
      (newline_list)))`,
    continuations: ["1:13-1:14", "3:5-3:6", "7:22-7:23"],
  },
  {
    name: "nested quoted here-documents inherit enclosing tabs and leading continuations",
    source: "\ncat <<-OUT\n$(cat <<'IN'\n\\\n\tIN\n)\nOUT\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dlessdash) end: (here_end word: (word (here_end_text)))))))))))))) trailing: (linebreak (newline_list
      (here_document_sequence line_end: (here_document_line_end) document:
      (here_document body: (here_document_body (command_substitution body:
      (command_substitution_body (complete_commands command: (complete_command
      body: (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence
      command: (command body: (simple_command name: (cmd_name (word (literal)))
      suffix: (cmd_suffix redirect: (io_redirect body: (io_here operator: (dless)
      end: (here_end word: (word (here_end_text)))))))))))))) (linebreak (newline_list
      (here_document_sequence line_end: (here_document_line_end) document:
      (here_document end: (here_document_end (here_document_end_text))))))))) end:
      (here_document_end (here_document_end_text)))))))`,
    continuations: ["3:0-3:1"],
  },
  {
    name: "quoted nested bodies keep text before inherited continuations",
    source: "\ncat <<OUT\n$(cat <<'IN'\n\\\\\\\n \nIN\n)\nOUT\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text))))))))))))))
      trailing: (linebreak (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document body: (here_document_body
      (command_substitution body: (command_substitution_body (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))) (linebreak (newline_list
      (here_document_sequence line_end: (here_document_line_end) document:
      (here_document body: (quoted_here_document_body (quoted_here_document_text))
      end: (here_document_end (here_document_end_text))))))))) end:
      (here_document_end (here_document_end_text)))))))`,
    continuations: ["3:2-3:3"],
  },
  {
    name: "comments and escaped newlines do not trigger body collection early",
    source:
      "\ncat <<FIRST \\\n  middle <<SECOND # declarations finish here\none\nFIRST\ntwo\nSECOND\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text))))) word:
      (word (literal)) redirect: (io_redirect body: (io_here operator: (dless) end:
      (here_end word: (word (here_end_text)))))))))))))) trailing: (linebreak
      (newline_list (here_document_sequence comment: (comment (comment_text))
      line_end: (here_document_line_end) document: (here_document body:
      (here_document_body (here_document_text)) end: (here_document_end
      (here_document_end_text))) document: (here_document body: (here_document_body
      (here_document_text)) end: (here_document_end (here_document_end_text)))))))`,
    continuations: ["1:12-1:13"],
  },
  {
    name: "continuations before a here-document line end preserve the sequence",
    source:
      "\ncat <<EOF; echo first\\\n\nbody\nEOF\nsecond\ncat <<END; echo third\\\n \\\n\nbody two\nEND\nfourth\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (io_redirect (io_here (dless) (here_end (word (here_end_text))))))))))) (separator_op) (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (word
      (literal)))))))))) (newline_list (here_document_sequence
      (here_document_line_end) (here_document (here_document_body
      (here_document_text)) (here_document_end (here_document_end_text)))))
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal)))))))))) (newline_list)
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))) (cmd_suffix (io_redirect (io_here
      (dless) (here_end (word (here_end_text))))))))))) (separator_op) (and_or (pipeline
      (pipe_sequence (command (simple_command (cmd_name (word (literal)))
      (cmd_suffix (word (literal)))))))))) (newline_list (here_document_sequence
      (here_document_line_end) (here_document (here_document_body
      (here_document_text)) (here_document_end (here_document_end_text)))))
      (complete_command (list (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:21-1:22", "6:21-6:22", "7:1-7:2"],
  },
  {
    name: "a continuation ending a here-document redirect line keeps a following command",
    source: "\ncat <<EOF \\\n\nEOF\necho after\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix redirect: (io_redirect body:
      (io_here operator: (dless) end: (here_end word: (word (here_end_text)))))))))))))
      separator: (newline_list (here_document_sequence line_end:
      (here_document_line_end) document: (here_document end: (here_document_end
      (here_document_end_text))))) command: (complete_command body: (list and_or:
      (and_or pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))) suffix: (cmd_suffix word:
      (word (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:10-1:11"],
  },
  {
    name: "pipeline negation permits continued layout before its command",
    source: "\n! \\\n  echo\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      negation: (bang) sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal))))))))))) trailing:
      (linebreak (newline_list)))`,
    continuations: ["1:2-1:3"],
  },
  {
    name: "line continuations preserve command boundaries before operators",
    source: "\nfirst\\\n  |second\nthird\\\n  ||fourth\nfifth\\\n  &&sixth\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))))) command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))))) operator: (or_if) pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))))) separator: (newline_list) command: (complete_command body:
      (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))
      operator: (and_if) pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["1:5-1:6", "3:5-3:6", "5:5-5:6"],
  },
  {
    name: "command layout preserves leading separator and connector continuations",
    source: "\n\\\na;  \\\n \\\nb &\\\nc; d  \\\n \\\n| e  \\\n \\\n&& f\n\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))) separator: (separator_op) and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command name: (cmd_name (word (literal)))))))) separator:
      (separator_op) and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence
      command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))) separator: (separator_op) and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))) command: (command body: (simple_command
      name: (cmd_name (word (literal))))))) operator: (and_if) pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: [
      "1:0-1:1",
      "2:4-2:5",
      "3:1-3:2",
      "4:3-4:4",
      "5:6-5:7",
      "6:1-6:2",
      "7:5-7:6",
      "8:1-8:2",
    ],
  },
  {
    name: "repeated continuations remain layout at command and connector boundaries",
    source: "\n\\\n\\\n:\nfirst|\\\nnext\nfirst\\\n\\\n&&next\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))) command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))))) separator: (newline_list) command: (complete_command body:
      (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))
      operator: (and_if) pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["1:0-1:1", "2:0-2:1", "4:6-4:7", "6:5-6:6", "7:0-7:1"],
  },
  {
    name: "line continuation before an empty logical line remains layout",
    source: "\nfirst\n\\\n\nsecond\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["2:0-2:1"],
  },
  {
    name: "a blank and line continuation before a separating newline share its run",
    source: "\nfirst \\\n\nsecond\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:6-1:7"],
  },
  {
    name: "continuation runs before blank lines stay layout",
    source: "\n\\\n\\\n\necho\n\\\n\\\n\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:0-1:1", "2:0-2:1", "5:0-5:1", "6:0-6:1"],
  },
  {
    name: "a continuation-only program stays layout",
    source: "\\\n\\\n",
    expected: `(program)`,
    continuations: ["0:0-0:1", "1:0-1:1"],
  },
  {
    name: "a trailing continuation after a command stays layout at the end of input",
    source: "\nfirst\\\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))))))))))))`,
    continuations: ["1:5-1:6"],
  },
  {
    name: "trailing continuation runs stay layout at the end of input",
    source: "\na \\\n\nb;\\\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal))))))))) terminator: (separator_op))))`,
    continuations: ["1:2-1:3", "3:2-3:3"],
  },
  {
    name: "a blank-led continuation run after a closed group reaches the end of input",
    source: "\n{ a; } \\\n\n\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (brace_group body: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))))))) terminator: (separator operator:
      (separator_op)))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:7-1:8"],
  },
  {
    name: "a continuation after for in preserves the wordlist",
    source: "\nfor i in\\\n a; do :; done\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command (for_clause
      (for_keyword) (name) (in (in_keyword)) (wordlist (word (literal)))
      (sequential_sep) (do_group (do_keyword) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator (separator_op))) (done_keyword)))))))))))
      (linebreak (newline_list)))`,
    continuations: ["1:8-1:9"],
  },
  {
    name: "for wordlist separators retain blank-leading continuation runs",
    source: "\nfor i in \\\n\\\nword; do :; done\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command
      (for_clause (for_keyword) name: (name) in: (in (in_keyword)) words: (wordlist
      word: (word (literal))) separator: (sequential_sep) body: (do_group
      (do_keyword) body: (compound_list body: (term and_or: (and_or pipeline:
      (pipeline sequence: (pipe_sequence command: (command body: (simple_command
      name: (cmd_name (word (literal))))))))) terminator: (separator operator:
      (separator_op))) (done_keyword))))))))))) trailing: (linebreak
      (newline_list)))`,
    continuations: ["1:9-1:10", "2:0-2:1"],
  },
  {
    name: "blank-leading for continuations preserve the header",
    source: "\nfor i \\\nin a; do :; done\nfor j \\\ndo :; done\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (compound_command (for_clause
      (for_keyword) (name) (in (in_keyword)) (wordlist (word (literal)))
      (sequential_sep) (do_group (do_keyword) (compound_list (term (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))))))))) (separator (separator_op))) (done_keyword))))))))))
      (newline_list) (complete_command (list (and_or (pipeline (pipe_sequence
      (command (compound_command (for_clause (for_keyword) (name) (do_group
      (do_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (done_keyword))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:6-1:7", "3:6-3:7"],
  },
  {
    name: "encoded continuations delimit adjacent words and the end of a for list",
    source: "\n: `for x in one\\\\\n ~user\\\\\n ; do :; done`\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (compound_command (for_clause
      (for_keyword) (name) (in (in_keyword)) (wordlist (word (literal)) (word
      (tilde_expansion (tilde_user (literal))))) (sequential_sep) (do_group
      (do_keyword) (compound_list (term (and_or (pipeline (pipe_sequence (command
      (simple_command (cmd_name (word (literal))))))))) (separator (separator_op)))
      (done_keyword))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:16-1:17", "2:7-2:8"],
  },
  {
    name: "raw newlines end redirect attachment while escaped newlines preserve it",
    source: "\n(:)\\\n2>first\\\n>second\n(:)\n>separate\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (compound_command (subshell
      body: (compound_list body: (term and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal)))))))))))) redirects: (redirect_list redirect:
      (io_redirect number: (io_number) body: (io_file filename: (filename word:
      (word (literal))))) redirect: (io_redirect body: (io_file filename: (filename
      word: (word (literal)))))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (compound_command (subshell body:
      (compound_list body: (term and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command name: (cmd_name (word
      (literal)))))))))))))))))) separator: (newline_list) command:
      (complete_command body: (list and_or: (and_or pipeline: (pipeline sequence:
      (pipe_sequence command: (command body: (simple_command prefix: (cmd_prefix
      redirect: (io_redirect body: (io_file filename: (filename word: (word
      (literal)))))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: ["1:3-1:4", "2:7-2:8"],
  },
  {
    name: "redirection token boundaries preserve intervening continuations",
    source: "\n2\\\n>out command >\\\ntarget\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command prefix:
      (cmd_prefix redirect: (io_redirect number: (io_number) body: (io_file
      filename: (filename word: (word (literal)))))) word: (cmd_word (word
      (literal))) suffix: (cmd_suffix redirect: (io_redirect body: (io_file
      filename: (filename word: (word (literal)))))))))))))) trailing: (linebreak
      (newline_list)))`,
    continuations: ["1:1-1:2", "2:14-2:15"],
  },
  {
    name: "internal blanks in continuation runs separate simple-command elements",
    source:
      "\necho\\\n \\\nargument\necho first\\\n\\\n \\\nsecond\n<input\\\n \\\ncommand\n<input\\\n \\\nNAME=value\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix word: (word
      (literal)))))))))) separator: (newline_list) command: (complete_command body:
      (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal))) suffix:
      (cmd_suffix word: (word (literal)) word: (word (literal)))))))))) separator:
      (newline_list) command: (complete_command body: (list and_or: (and_or
      pipeline: (pipeline sequence: (pipe_sequence command: (command body:
      (simple_command prefix: (cmd_prefix redirect: (io_redirect body: (io_file
      filename: (filename word: (word (literal)))))) word: (cmd_word (word
      (literal)))))))))) separator: (newline_list) command: (complete_command body:
      (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command prefix: (cmd_prefix redirect: (io_redirect
      body: (io_file filename: (filename word: (word (literal))))) assignment:
      (assignment_word name: (variable_name) value: (assignment_value
      (literal)))))))))))) trailing: (linebreak (newline_list)))`,
    continuations: [
      "1:4-1:5",
      "2:1-2:2",
      "4:10-4:11",
      "5:0-5:1",
      "6:1-6:2",
      "8:6-8:7",
      "9:1-9:2",
      "11:6-11:7",
      "12:1-12:2",
    ],
  },
  {
    name: "a continuation followed by blank separates command words",
    source: "\necho \\\n  three\nnext\n",
    expected: `(program leading: (linebreak (newline_list)) commands: (complete_commands
      command: (complete_command body: (list and_or: (and_or pipeline: (pipeline
      sequence: (pipe_sequence command: (command body: (simple_command name:
      (cmd_name (word (literal))) suffix: (cmd_suffix word: (word
      (literal)))))))))) separator: (newline_list) command: (complete_command body:
      (list and_or: (and_or pipeline: (pipeline sequence: (pipe_sequence command:
      (command body: (simple_command name: (cmd_name (word (literal)))))))))))
      trailing: (linebreak (newline_list)))`,
    continuations: ["1:5-1:6"],
  },
  {
    name: "a removed newline after a tilde prefix ends the prefix",
    source: "\necho ~user\\\n next\na=~user\\\n cmd\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (tilde_expansion (tilde_user (literal))))
      (word (literal)))))))))) (newline_list) (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_prefix
      (assignment_word (variable_name) (assignment_value (tilde_expansion
      (tilde_user (literal)))))) (cmd_word (word (literal))))))))))) (linebreak
      (newline_list)))`,
    continuations: ["1:10-1:11", "3:7-3:8"],
  },
  {
    name: "encoded continuations end argument and assignment tilde users",
    source: "\n: `: ~user\\\\\n :`\n: `A=~user\\\\\n :`\n",
    expected: `(program (linebreak (newline_list)) (complete_commands (complete_command
      (list (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name
      (word (literal))) (cmd_suffix (word (backquote_substitution
      (backquote_substitution_body (complete_commands (complete_command (list
      (and_or (pipeline (pipe_sequence (command (simple_command (cmd_name (word
      (literal))) (cmd_suffix (word (tilde_expansion (tilde_user (literal)))) (word
      (literal)))))))))))))))))))))) (newline_list) (complete_command (list (and_or
      (pipeline (pipe_sequence (command (simple_command (cmd_name (word (literal)))
      (cmd_suffix (word (backquote_substitution (backquote_substitution_body
      (complete_commands (complete_command (list (and_or (pipeline (pipe_sequence
      (command (simple_command (cmd_prefix (assignment_word (variable_name)
      (assignment_value (tilde_expansion (tilde_user (literal)))))) (cmd_word (word
      (literal))))))))))))))))))))))) (linebreak (newline_list)))`,
    continuations: ["1:11-1:12", "3:11-3:12"],
  },
]) {
  test(`sh: ${name} preserves the structure and continuation ranges`, () => {
    const output = parseValidCst(writeSource(name, source));
    assert.equal(
      namedStructure(output, expected.includes(": ")),
      expected.replace(/[ \n]+/g, " "),
      name,
    );
    assert.deepEqual(continuationManifest(output), continuations, name);
  });
}

test("collating names stay whole between expansions while bracket members remain separate", () => {
  const parser = createParser(language);
  const root = parser.parse(
    `case x in [ch][[.ch.]][[=ch=]][[.ab\${x}cd.]]) :;; esac\n`,
  ).rootNode;
  assert.equal(root.hasError, false);
  assert.deepEqual(
    root
      .descendantsOfType([
        "pattern_bracket_character_source",
        "pattern_collating_symbol_character_source",
        "pattern_equivalence_class_character_source",
      ])
      .map((node) => node.text),
    ["c", "h", "ch", "ch", "ab", "cd"],
  );
});

test("parameter word escapes cannot become continuation extras", () => {
  for (const fixture of [
    {
      name: "unquoted default escaped closer",
      initial: `echo \${#-}\n`,
      source: `echo \${#-\\}}\n`,
      insert: "\\}",
      byte: 9,
      escape: "escaped_character",
      range: "0:9-0:11",
    },
    {
      name: "quoted default escaped backslash",
      initial: `echo "\${#-}"\n`,
      source: `echo "\${#-\\\\}"\n`,
      insert: "\\\\",
      byte: 10,
      escape: "double_quote_escape",
      range: "0:10-0:12",
    },
    {
      name: "quoted error escaped closer",
      initial: `echo "\${#?}"\n`,
      source: `echo "\${#?\\}}"\n`,
      insert: "\\}",
      byte: 10,
      escape: "double_quote_escape",
      range: "0:10-0:12",
    },
    {
      name: "unquoted error escaped backslash",
      initial: `echo \${#?}\n`,
      source: `echo \${#?\\\\}\n`,
      insert: "\\\\",
      byte: 9,
      escape: "escaped_character",
      range: "0:9-0:11",
    },
  ]) {
    const initial = writeSource(`${fixture.name}-initial`, fixture.initial);
    const source = writeSource(fixture.name, fixture.source);
    const output = parseValidCst(source);
    assertNodeCount(output, "parameter_length_operator", 0);
    assertNodeCount(output, "parameter_value_operator", 1);
    assertNodeCount(output, "parameter_word", 1);
    assertNodeCount(output, fixture.escape, 1);
    assertCstRange(output, fixture.range, fixture.escape);
    assert.deepEqual(continuationManifest(output), [], fixture.name);
    assertIncrementalEqualsFresh(initial, source, fixture.name, {
      byte: fixture.byte,
      deleteBytes: 0,
      insert: fixture.insert,
    });
  }
});

test("sh: quoting a backquote preserves comment continuation removal before inner tokenization", () => {
  const body = "`a #x\\\nb\n`";
  const unquotedText = `echo ${body}\n`;
  const unquoted = writeSource("unquoted-backquote-comment", unquotedText);
  const quoted = writeSource("quoted-backquote-comment", `echo "${body}"\n`);
  const initialOutput = parseValidCst(unquoted);
  assertOccurrenceCount(initialOutput, "name: cmd_name", 2);
  assertOccurrenceCount(initialOutput, "comment\n", 1);
  assertNodeCount(initialOutput, "comment_text", 1);
  assertCstRange(initialOutput, "0:8-1:1", "comment");
  assertCstRange(initialOutput, "0:9-1:1", "comment_text");
  assertCstRange(initialOutput, "0:10-0:11", "line_continuation");
  const output = parseValidCst(quoted);
  assertOccurrenceCount(output, "name: cmd_name", 2);
  assertOccurrenceCount(output, "comment\n", 1);
  assertNodeCount(output, "comment_text", 1);
  assertCstRange(output, "0:9-1:1", "comment");
  assertCstRange(output, "0:10-1:1", "comment_text");
  assertCstRange(output, "0:11-0:12", "line_continuation");
  assertIncrementalEqualsFresh(
    unquoted,
    quoted,
    "quote-backquote-comment",
    { byte: 5, deleteBytes: 0, insert: '"' },
    { byte: unquotedText.length, deleteBytes: 0, insert: '"' },
  );
  assertIncrementalEqualsFresh(
    quoted,
    unquoted,
    "unquote-backquote-comment",
    { byte: unquotedText.length, deleteBytes: 1, insert: "" },
    { byte: 5, deleteBytes: 1, insert: "" },
  );
});

test("sh: backquote ancestors remove continuations before inner tokenization with either outer quote context", () => {
  for (const { count, ranges } of [
    { count: 7, ranges: ["0:10-0:16"] },
    { count: 15, ranges: ["0:10-0:18", "0:18-0:24"] },
  ]) {
    const body = `\`: \\\`: ${"\\".repeat(count)}\n :\\\`\``;
    const unquotedText = `: ${body}\n`;
    const unquoted = writeSource(`unquoted-ancestor-${count}`, unquotedText);
    const quoted = writeSource(`quoted-ancestor-${count}`, `: "${body}"\n`);
    const initialOutput = parseValidCst(unquoted);
    assertOccurrenceCount(initialOutput, "name: cmd_name", 3);
    assertCstRange(
      initialOutput,
      `0:${8 + count}-0:${9 + count}`,
      "line_continuation",
    );
    const output = parseValidCst(quoted);
    assertOccurrenceCount(output, "name: cmd_name", 3);
    assert.deepEqual(
      parseCst(output)
        .filter((entry) => entry.content.startsWith("escaped_character "))
        .map((entry) => entry.range),
      ranges,
    );
    assertCstRange(
      output,
      `0:${9 + count}-0:${10 + count}`,
      "line_continuation",
    );
    assertIncrementalEqualsFresh(
      unquoted,
      quoted,
      `quote-ancestor-${count}`,
      { byte: 2, deleteBytes: 0, insert: '"' },
      { byte: unquotedText.length, deleteBytes: 0, insert: '"' },
    );
    assertIncrementalEqualsFresh(
      quoted,
      unquoted,
      `unquote-ancestor-${count}`,
      { byte: unquotedText.length, deleteBytes: 1, insert: "" },
      { byte: 2, deleteBytes: 1, insert: "" },
    );
  }
});

test("sh: backquote escape leaves retain their full source across run edits", () => {
  const prefix = "before\n: `: ";
  const suffix = "* tail`\nafter\n";
  const cases = [
    { count: 1, ranges: ["1:5-1:7"] },
    { count: 2, ranges: ["1:5-1:8"] },
    { count: 3, ranges: ["1:5-1:8"] },
    { count: 4, ranges: ["1:5-1:9"] },
    { count: 5, ranges: ["1:5-1:9", "1:9-1:11"] },
    { count: 6, ranges: ["1:5-1:9", "1:9-1:12"] },
    { count: 7, ranges: ["1:5-1:9", "1:9-1:12"] },
    { count: 8, ranges: ["1:5-1:9", "1:9-1:13"] },
  ].map(({ count, ranges }) => {
    const source = writeSource(
      `backquote-escape-${count}`,
      prefix + "\\".repeat(count) + suffix,
    );
    const output = parseValidCst(source);
    assert.deepEqual(
      parseCst(output)
        .filter((entry) => entry.content.startsWith("escaped_character "))
        .map((entry) => entry.range),
      ranges,
      `${count} raw backslashes before a pattern character`,
    );
    return { count, source };
  });

  for (let index = 1; index < cases.length; index += 1) {
    const previous = cases[index - 1];
    const current = cases[index];
    const byte = prefix.length + previous.count;
    assertIncrementalEqualsFresh(
      previous.source,
      current.source,
      `extend-backquote-escape-${previous.count}`,
      { byte, deleteBytes: 0, insert: "\\" },
    );
    assertIncrementalEqualsFresh(
      current.source,
      previous.source,
      `shorten-backquote-escape-${current.count}`,
      { byte, deleteBytes: 1, insert: "" },
    );
  }
});

test("sh: replacing arithmetic blanks with vertical tabs and form feeds preserves the CST", () => {
  for (const [name, whitespace] of [
    ["vertical-tab", "\v"],
    ["form-feed", "\f"],
  ]) {
    const initial = writeSource(
      `arithmetic-${name}-initial`,
      "echo $((1 + 2))\n",
    );
    const final = writeSource(
      `arithmetic-${name}-final`,
      `echo $((1${whitespace}+ 2))\n`,
    );
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `replace-arithmetic-space-with-${name}`,
      { byte: 9, deleteBytes: 1, insert: whitespace },
    )) {
      assertCstRange(output, "0:8-0:13", "arithmetic_binary_expression");
    }
    assertIncrementalEqualsFresh(
      final,
      initial,
      `replace-arithmetic-${name}-with-space`,
      { byte: 9, deleteBytes: 1, insert: " " },
    );
  }
});

test("sh: backquote bracket escapes retain logical range endpoints and separate members", () => {
  const slash = "\\";
  const cases = [
    {
      name: "escaped-ordinary-endpoint",
      source: ": `: [0-\\\\z]`\n",
      range: "0:6-0:11",
      escapes: ["0:8-0:11"],
    },
    {
      name: "complete-raw-pair-endpoint",
      source: ": `: [0-\\\\\\\\z]`\n",
      range: "0:6-0:12",
      escapes: ["0:8-0:12"],
    },
    {
      name: "complete-trailing-member",
      source: ": `: [0-\\\\\\\\\\\\\\\\z]`\n",
      range: "0:6-0:12",
      escapes: ["0:8-0:12", "0:12-0:16"],
    },
    {
      name: "nested-backquote-endpoint",
      source: ": `: \\`: [0-\\\\\\\\\\\\\\\\z]\\``\n",
      range: "0:10-0:20",
      escapes: ["0:12-0:20"],
    },
    {
      name: "nested-backquote-separate-member",
      source: ": `: \\`: [0-\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\z]\\``\n",
      range: "0:10-0:20",
      escapes: ["0:12-0:20", "0:20-0:28"],
    },
  ];
  const paths = new Map();
  for (const entry of cases) {
    const source = writeSource(entry.name, entry.source);
    paths.set(entry.name, source);
    const output = parseValidCst(source);
    assertOccurrenceCount(output, "pattern_bracket_range_source", 1);
    assertCstRange(output, entry.range, "pattern_bracket_range_source");
    assertOccurrenceCount(output, "escaped_character", entry.escapes.length);
    for (const range of entry.escapes) {
      assertCstRange(output, range, "escaped_character");
    }
  }

  for (const { initialName, finalName, offset, inserted } of [
    {
      initialName: "escaped-ordinary-endpoint",
      finalName: "complete-raw-pair-endpoint",
      offset: 8,
      inserted: 2,
    },
    {
      initialName: "complete-raw-pair-endpoint",
      finalName: "complete-trailing-member",
      offset: 8,
      inserted: 4,
    },
    {
      initialName: "nested-backquote-endpoint",
      finalName: "nested-backquote-separate-member",
      offset: 12,
      inserted: 8,
    },
  ]) {
    const initial = paths.get(initialName);
    const final = paths.get(finalName);
    assertIncrementalEqualsFresh(initial, final, `grow-${initialName}`, {
      byte: offset,
      deleteBytes: 0,
      insert: slash.repeat(inserted),
    });
    assertIncrementalEqualsFresh(final, initial, `shrink-${finalName}`, {
      byte: offset,
      deleteBytes: inserted,
      insert: "",
    });
  }
});

test("sh: adjacent comment continuations retain raw prefixes across edits", () => {
  const slash = "\\";
  const prefix = `: "\`: ${slash}"${slash}\`#x${slash.repeat(3)}\n`;
  const suffix = `\nworld\n${slash}\`${slash}"\`"\n`;
  const terminated = writeSource(
    "adjacent-comment-terminated",
    prefix + slash.repeat(2) + suffix,
  );
  const continued = writeSource(
    "adjacent-comment-continued",
    prefix + slash.repeat(4) + suffix,
  );
  const carried = writeSource(
    "comment-continuation-from-prefix",
    prefix + suffix,
  );
  const carriedOutput = parseValidCst(carried);
  assertOccurrenceCount(carriedOutput, "name: cmd_name", 2);
  assertOccurrenceCount(carriedOutput, "comment\n", 1);
  assertNodeCount(carriedOutput, "comment_text", 1);
  assert.equal(continuationManifest(carriedOutput).length, 1);
  assertCstRange(carriedOutput, "0:10-2:5", "comment");
  assertCstRange(carriedOutput, "0:11-2:5", "comment_text");
  assertCstRange(carriedOutput, "0:14-0:15", "line_continuation");
  const terminatedOutput = parseValidCst(terminated);
  assertOccurrenceCount(terminatedOutput, "name: cmd_name", 3);
  assertOccurrenceCount(terminatedOutput, "comment\n", 1);
  assertNodeCount(terminatedOutput, "comment_text", 1);
  assert.equal(continuationManifest(terminatedOutput).length, 1);
  assertCstRange(terminatedOutput, "0:10-1:2", "comment");
  assertCstRange(terminatedOutput, "0:11-1:2", "comment_text");
  assertCstRange(terminatedOutput, "0:14-0:15", "line_continuation");
  assertCstRange(terminatedOutput, "2:0-2:5", "name: cmd_name");
  const continuedOutput = parseValidCst(continued);
  assertOccurrenceCount(continuedOutput, "name: cmd_name", 2);
  assertOccurrenceCount(continuedOutput, "comment\n", 1);
  assertNodeCount(continuedOutput, "comment_text", 1);
  assert.equal(continuationManifest(continuedOutput).length, 2);
  assertCstRange(continuedOutput, "0:10-2:5", "comment");
  assertCstRange(continuedOutput, "0:11-2:5", "comment_text");
  assertCstRange(continuedOutput, "0:14-0:15", "line_continuation");
  assertCstRange(continuedOutput, "1:3-1:4", "line_continuation");
  assertIncrementalEqualsFresh(
    carried,
    terminated,
    "interrupt-carried-comment",
    {
      byte: prefix.length,
      deleteBytes: 0,
      insert: slash.repeat(2),
    },
  );
  assertIncrementalEqualsFresh(terminated, carried, "restore-carried-comment", {
    byte: prefix.length,
    deleteBytes: 2,
    insert: "",
  });
  assertIncrementalEqualsFresh(
    terminated,
    continued,
    "extend-adjacent-comment-run",
    { byte: prefix.length + 2, deleteBytes: 0, insert: slash.repeat(2) },
  );
  assertIncrementalEqualsFresh(
    continued,
    terminated,
    "shorten-adjacent-comment-run",
    { byte: prefix.length + 2, deleteBytes: 2, insert: "" },
  );
});

test("sh: folded continuations preserve keyword and function-name classification", () => {
  for (const [name, sourceText, node, range] of [
    [
      "opening-keyword",
      ": `if\\\\\n :; then :; fi`\n",
      "if_keyword",
      "0:3-0:5",
    ],
    ["function-name", ": `f\\\\\n() { :; }`\n", "fname", "0:3-0:4"],
    ["spaced-function-name", ": `f \\\\\n() { :; }`\n", "fname", "0:3-0:4"],
  ]) {
    const source = writeSource(name, sourceText);
    const output = parseValidCst(source);
    assertCstRange(output, range, node);
    assertOccurrenceCount(output, node, 1);
    const newline = sourceText.indexOf("\n");
    assert.deepEqual(lineContinuationManifest(runQuery(source)), [
      `0:${newline - 1}-0:${newline}`,
    ]);
  }
  for (const [name, sourceText, continuations] of [
    ["nested-start", ": `if\\`:\\``\n", []],
    ["literal-slash-three", ": `if\\\\\\\n`\n", ["0:7-0:8"]],
    ["literal-slash-four", ": `if\\\\\\\\\n`\n", []],
  ]) {
    const source = writeSource(name, sourceText);
    const output = parseValidCst(source);
    assertOccurrenceCount(output, "if_keyword", 0);
    assertContains(output, "cmd_name");
    assert.deepEqual(lineContinuationManifest(runQuery(source)), continuations);
  }
});

test("sh: function-name edits enforce special built-in restrictions on logical source", () => {
  for (const [name, initial] of [
    ["continued-export", "ex\\\nport_() { :; }\n"],
    ["continued-readonly", "rea\\\ndonly_ () { :; }\n"],
    ["command-substitution", "echo $(continue_() { :; })\n"],
    ["backquote-substitution", ": `un\\\\\nset_() { :; }`\n"],
    ["here-document-substitution", "cat <<EOF\n$(trap_() { :; })\nEOF\n"],
  ]) {
    const byte = initial.indexOf("_");
    const invalid = initial.slice(0, byte) + initial.slice(byte + 1);
    const validSource = writeSource(`${name}-valid`, initial);
    const invalidSource = writeSource(`${name}-invalid`, invalid);
    for (const output of parseRecoveryAfterEdits(
      validSource,
      invalidSource,
      name,
      { byte, deleteBytes: 1, insert: "" },
    )) {
      assert.equal(hasRecovery(output), true, `${name}\n${output}`);
    }
    for (const output of assertIncrementalEqualsFresh(
      invalidSource,
      validSource,
      `${name}-repair`,
      { byte, deleteBytes: 0, insert: "_" },
    )) {
      assertNodeCount(output, "fname", 1);
    }
  }
});

test("sh: realistic function structure remains queryable", () => {
  const functionStructure = [
    "sample_log() {",
    "  cat <<'SAMPLE'",
    "run: 2026-08-01T15:24:00Z",
    "suite: checkout-api",
    "check: creates order | 142ms | PASS",
    "check: rejects expired card | 87ms | FAIL",
    "failure: rejects expired card: expected 422, got 500",
    "SAMPLE",
    "}",
    "",
    "summarize() {",
    "  run_value=",
    "  suite_value=",
    "  pass_count=0",
    "  fail_count=0",
    "  total_ms=0",
    "",
    "  printf '%s\\n' 'CI test summary'",
    "",
    '  while IFS= read -r line || [ -n "$line" ]; do',
    "    case $line in",
    "    'run: '*)",
    "      [ -z \"$run_value\" ] || invalid_input 'duplicate run'",
    "      run_value=$(printf '%s\\n' \"$line\" | sed 's/^run: //')",
    "      [ -n \"$run_value\" ] || invalid_input 'empty run'",
    "      printf 'run: %s\\n' \"$run_value\"",
    "      ;;",
    "    'suite: '*)",
    "      [ -n \"$run_value\" ] || invalid_input 'suite before run'",
    "      [ -z \"$suite_value\" ] || invalid_input 'duplicate suite'",
    "      suite_value=$(printf '%s\\n' \"$line\" | sed 's/^suite: //')",
    "      [ -n \"$suite_value\" ] || invalid_input 'empty suite'",
    "      printf 'suite: %s\\n' \"$suite_value\"",
    "      ;;",
    "    'check: '*)",
    "      [ -n \"$suite_value\" ] || invalid_input 'check before suite'",
    "      check_data=$(printf '%s\\n' \"$line\" | sed 's/^check: //')",
    "      IFS='|' read -r check_name check_duration check_status <<EOF",
    "$check_data",
    "EOF",
    "      check_name=$(printf '%s\\n' \"$check_name\" | trim)",
    "      check_duration=$(printf '%s\\n' \"$check_duration\" | trim)",
    "      check_status=$(printf '%s\\n' \"$check_status\" | trim)",
    '      [ "$check_data" = "$check_name | $check_duration | $check_status" ] || invalid_input \'malformed check\'',
    "      case $check_duration in",
    "      *ms) duration_value=$(printf '%s\\n' \"$check_duration\" | sed 's/ms$//') ;;",
    "      *) invalid_input 'check duration must end in ms' ;;",
    "      esac",
    "      case $duration_value in",
    "      '' | *[!0-9]*) invalid_input 'check duration must be an integer' ;;",
    "      esac",
    "      case $check_status in",
    "      PASS)",
    "        pass_count=$((pass_count + 1))",
    "        ;;",
    "      FAIL)",
    "        fail_count=$((fail_count + 1))",
    "        ;;",
    "      *)",
    "        invalid_input 'check status must be PASS or FAIL'",
    "        ;;",
    "      esac",
    "      total_ms=$((total_ms + duration_value))",
    '      printf \'%s %s (%sms)\\n\' "$check_status" "$check_name" "$duration_value"',
    "      ;;",
    "    'failure: '*)",
    "      [ \"$fail_count\" -gt 0 ] || invalid_input 'failure without a failed check'",
    "      failure_data=$(printf '%s\\n' \"$line\" | sed 's/^failure: //')",
    "      IFS=: read -r failure_name failure_message <<EOF",
    "$failure_data",
    "EOF",
    "      failure_name=$(printf '%s\\n' \"$failure_name\" | trim)",
    "      failure_message=$(printf '%s\\n' \"$failure_message\" | trim)",
    '      [ "$failure_data" = "$failure_name: $failure_message" ] || invalid_input \'malformed failure\'',
    '      [ -n "$failure_name" ] && [ -n "$failure_message" ] || invalid_input \'empty failure\'',
    '      printf \'  failure: %s: %s\\n\' "$failure_name" "$failure_message"',
    "      ;;",
    "    '')",
    "      ;;",
    "    *)",
    "      invalid_input 'unknown record'",
    "      ;;",
    "    esac",
    "  done",
    "",
    "  [ -n \"$run_value\" ] || invalid_input 'missing run'",
    "  [ -n \"$suite_value\" ] || invalid_input 'missing suite'",
    '  [ "$pass_count" -gt 0 ] || [ "$fail_count" -gt 0 ] || invalid_input \'missing check\'',
    '  printf \'result: %s passed, %s failed, %sms total\\n\' "$pass_count" "$fail_count" "$total_ms"',
    "",
    '  [ "$fail_count" -eq 0 ]',
    "}",
    "",
  ].join("\n");
  const source = writeSource("function-structure", functionStructure);
  runParse({ description: "function structure", format: "tree", source });
  const queryOutput = runQuery(source);
  assertContains(queryOutput, "sample_log");
  assertContains(queryOutput, "summarize");
});

function assignmentNames(output, source) {
  const bytes = Buffer.from(source);
  return parseCst(output)
    .filter((entry) => {
      const { field, type } = nodeIdentity(entry);
      return field === "name" && type === "variable_name";
    })
    .map((entry) => {
      const [start, end] = entry.range
        .split("-")
        .map((point) => sourceByteOffset(source, point));
      return bytes.subarray(start, end).toString();
    });
}

test("sh: continued declaration arguments preserve assignment structure", () => {
  for (const compact of [
    "command command readonly x=sh y=~/bin\n",
    ": `command export x=sh`\n",
    "cat <<END\n$(command export x=sh)\nEND\n",
  ]) {
    const continued = compact
      .replaceAll("command", "com\\\nmand")
      .replaceAll("export", "ex\\\nport")
      .replaceAll("readonly", "read\\\nonly")
      .replaceAll("x=sh", "x\\\n=sh");
    assertSameLogicalProjection(
      "declaration-continuations",
      parseValidCst(writeSource("declaration-compact", compact)),
      parseValidCst(writeSource("declaration-continued", continued)),
    );
  }
});

test("sh: declaration edits reclassify reused suffixes in both directions", () => {
  for (const {
    name,
    initial,
    byte,
    remove,
    insert,
    beforeNames,
    afterNames,
  } of [
    {
      name: "command-name",
      initial: "export x=sh >out y=~\n",
      byte: 0,
      remove: "export",
      insert: "printf",
      beforeNames: ["x", "y"],
      afterNames: [],
    },
    {
      name: "command-option",
      initial: "command command export x=sh\n",
      byte: 8,
      remove: "",
      insert: "-- ",
      beforeNames: ["x"],
      afterNames: [],
    },
    {
      name: "quoted-utility",
      initial: "command export x=sh\n",
      byte: 8,
      remove: "export",
      insert: '"export"',
      beforeNames: ["x"],
      afterNames: ["x"],
    },
    {
      name: "assignment-name",
      initial: "readonly x=sh y=~\n",
      byte: 9,
      remove: "x",
      insert: "1x",
      beforeNames: ["x", "y"],
      afterNames: ["y"],
    },
    {
      name: "assignment-equals",
      initial: "readonly x=sh y=~\n",
      byte: 10,
      remove: "=",
      insert: "",
      beforeNames: ["x", "y"],
      afterNames: ["y"],
    },
    {
      name: "nested-command",
      initial: 'readonly x="$(echo a=b)" y=~\n',
      byte: 14,
      remove: "echo",
      insert: "export",
      beforeNames: ["x", "y"],
      afterNames: ["x", "a", "y"],
    },
  ]) {
    assert.equal(initial.slice(byte, byte + remove.length), remove, name);
    const final =
      initial.slice(0, byte) + insert + initial.slice(byte + remove.length);
    const initialSource = writeSource(`${name}-before`, initial);
    const finalSource = writeSource(`${name}-after`, final);
    for (const [before, after, text, deleteBytes, replacement, expected] of [
      [initialSource, finalSource, final, remove.length, insert, afterNames],
      [finalSource, initialSource, initial, insert.length, remove, beforeNames],
    ]) {
      for (const output of assertIncrementalEqualsFresh(before, after, name, {
        byte,
        deleteBytes,
        insert: replacement,
      })) {
        assert.deepEqual(assignmentNames(output, text), expected, name);
      }
    }
  }
});

test("sh: encoded backquote continuations preserve I/O number classification", () => {
  for (const prefix of [": `", ": `: ", ": `A= ", ": `: arg "]) {
    const initial = writeSource(
      "backquote-io-number-adjacent",
      `${prefix}2>out\`\n`,
    );
    const final = writeSource(
      "backquote-io-number-continued",
      `${prefix}2${"\\".repeat(2)}\n>out\`\n`,
    );
    const output = parseValidCst(final);
    assertCstRange(
      output,
      `0:${prefix.length}-0:${prefix.length + 1}`,
      "io_number",
    );
    assertCstRange(
      output,
      `0:${prefix.length + 2}-0:${prefix.length + 3}`,
      "line_continuation",
    );
    assertIncrementalEqualsFresh(
      initial,
      final,
      "continue-backquote-io-number",
      {
        byte: prefix.length + 1,
        deleteBytes: 0,
        insert: `${"\\".repeat(2)}\n`,
      },
    );
    assertIncrementalEqualsFresh(final, initial, "join-backquote-io-number", {
      byte: prefix.length + 1,
      deleteBytes: 3,
      insert: "",
    });
  }
});

test("sh: I/O number classification survives quoted filename and continuation edits", () => {
  for (const { name, marked, ioNumbers } of [
    { name: "quoted-prefix", marked: "echo >''2§>3\n", ioNumbers: 0 },
    { name: "quoted-tail", marked: "echo >2§''>3\n", ioNumbers: 0 },
    { name: "assignment-value", marked: "x=2§>3\n", ioNumbers: 0 },
    { name: "separated-filename", marked: "echo >2§ >3\n", ioNumbers: 0 },
    { name: "descriptor", marked: "echo 2§>3\n", ioNumbers: 1 },
  ]) {
    const offset = marked.indexOf("§");
    const plain = writeSource(`io-word-${name}-plain`, marked.replace("§", ""));
    const continued = writeSource(
      `io-word-${name}-continued`,
      marked.replace("§", "\\\n"),
    );
    const plainOutput = parseValidCst(plain);
    const output = parseValidCst(continued);
    assertNodeCount(output, "io_number", ioNumbers);
    assert.deepEqual(continuationManifest(output), [
      `0:${offset}-0:${offset + 1}`,
    ]);
    assertSameLogicalProjection(name, plainOutput, output);
    assertIncrementalEqualsFresh(plain, continued, `continue-io-${name}`, {
      byte: offset,
      deleteBytes: 0,
      insert: "\\\n",
    });
    assertIncrementalEqualsFresh(continued, plain, `join-io-${name}`, {
      byte: offset,
      deleteBytes: 2,
      insert: "",
    });
  }
  for (const { name, invalid, offset } of [
    { name: "output-filename", invalid: "echo >2>3\n", offset: 6 },
    { name: "input-filename", invalid: "<2>x\n", offset: 1 },
    {
      name: "continued-output-filename",
      invalid: "echo >2\\\n>3\n",
      offset: 6,
    },
    { name: "continued-input-filename", invalid: "<2\\\n>x\n", offset: 1 },
  ]) {
    const source = writeSource(`io-word-${name}-invalid`, invalid);
    const { status } = runParse({
      source,
      description: name,
      mode: "recovery",
    });
    assert.equal(status, 1);
    const repaired = writeSource(
      `io-word-${name}-quoted`,
      `${invalid.slice(0, offset)}''${invalid.slice(offset)}`,
    );
    for (const output of assertIncrementalEqualsFresh(
      source,
      repaired,
      `quote-${name}`,
      { byte: offset, deleteBytes: 0, insert: "''" },
    )) {
      assertNodeCount(output, "io_number", 0);
    }
  }
});

test("sh: case closers and keyword headers survive edits", () => {
  const emptyNsItemBodyInitial = writeSource(
    "case-ns-item-body-initial",
    lines("case x in x) run", "esac"),
  );
  const emptyNsItemBodyFinal = writeSource(
    "case-ns-item-body-final",
    lines("case x in x)", "esac"),
  );
  parseRecoveryAfterEdits(
    emptyNsItemBodyInitial,
    emptyNsItemBodyFinal,
    "delete-ns-item-body",
    { byte: 12, deleteBytes: 4, insert: "" },
  );

  const headerSeparatorInitial = writeSource(
    "for-header-separator-initial",
    lines("for x; do :; done", "after"),
  );
  const headerSeparatorFinal = writeSource(
    "for-header-separator-final",
    lines("for; do :; done", "after"),
  );
  parseRecoveryAfterEdits(
    headerSeparatorInitial,
    headerSeparatorFinal,
    "delete-for-name-before-separator",
    { byte: 3, deleteBytes: 2, insert: "" },
  );

  const loneSeparatorInitial = writeSource(
    "lone-separator-initial",
    lines("a; b"),
  );
  const loneSeparatorFinal = writeSource("lone-separator-final", lines("a; ;"));
  parseRecoveryAfterEdits(
    loneSeparatorInitial,
    loneSeparatorFinal,
    "replace-command-with-lone-separator",
    { byte: 3, deleteBytes: 1, insert: ";" },
  );
});

test("sh: reserved-word closers keep their term stable across edits", () => {
  const blankInitial = writeSource(
    "closer-blank-initial",
    lines("if a", "then b ", "else c", "fi"),
  );
  const blankFinal = writeSource(
    "closer-blank-final",
    lines("if a", "then b ", "exse c", "fi"),
  );
  assertIncrementalEqualsFresh(blankInitial, blankFinal, "closer-blank", {
    byte: 14,
    deleteBytes: 1,
    insert: "x",
  });

  const elseInitial = writeSource(
    "closer-else-initial",
    lines("if", "d", "then \\", " c", "else", "fi"),
  );
  const elseFinal = writeSource(
    "closer-else-final",
    lines("if", "d", "then \\", " c", "el#se", "fi"),
  );
  assertIncrementalEqualsFresh(
    elseInitial,
    elseFinal,
    "closer-else",
    { byte: 0, deleteBytes: 0, insert: "" },
    { byte: 17, deleteBytes: 0, insert: "#" },
  );

  const elifInitial = writeSource(
    "closer-elif-initial",
    lines("_()if", "sac;then \\", " c", "elif", "fi"),
  );
  const elifFinal = writeSource(
    "closer-elif-final",
    lines("_()if", "c;then \\", " c", "e=lif", "fi"),
  );
  assertIncrementalEqualsFresh(
    elifInitial,
    elifFinal,
    "closer-elif",
    { byte: 6, deleteBytes: 2, insert: "" },
    { byte: 19, deleteBytes: 0, insert: "=" },
  );

  const blankLineInitial = writeSource(
    "closer-blank-line-initial",
    lines("if", "e", "then \\", " ", "else", "fi"),
  );
  const blankLineFinal = writeSource(
    "closer-blank-line-final",
    lines("if", "e", "then \\", " -", "els", "fi"),
  );
  assertIncrementalEqualsFresh(
    blankLineInitial,
    blankLineFinal,
    "closer-blank-line",
    { byte: 13, deleteBytes: 0, insert: "-" },
    { byte: 0, deleteBytes: 0, insert: "" },
    { byte: 18, deleteBytes: 1, insert: "" },
  );
});

test("sh: a compound-list closer stays stable when an edit turns it into a command", () => {
  const withClose = writeSource(
    "closer-stable-initial",
    "if x; then a\\\n\nelse b\nfi\n",
  );
  const withCommand = writeSource(
    "closer-stable-final",
    "if x; then a\\\n\nelsXe b\nfi\n",
  );
  assertIncrementalEqualsFresh(withClose, withCommand, "closer-stable-else", {
    byte: 18,
    deleteBytes: 0,
    insert: "X",
  });

  const chainClose = writeSource(
    "closer-chain-initial",
    "if a; then b\\\n\nelif c; then d\\\n\nelse e\\\n\nfi\n",
  );
  const chainCommand = writeSource(
    "closer-chain-final",
    "if a; then b\\\n\nelif c; then d\\\n\nelsXe e\\\n\nfi\n",
  );
  assertIncrementalEqualsFresh(
    chainClose,
    chainCommand,
    "closer-stable-chain",
    { byte: 35, deleteBytes: 0, insert: "X" },
  );
});

test("sh: compound-list and case branches retain their public structure", () => {
  const branchInitial = writeSource(
    "compound-list-branch-initial",
    lines(
      "f() {",
      " a=",
      " if :; then",
      "  :",
      " else",
      "  :",
      " fi",
      " b=",
      "}",
    ),
  );
  const branchFinal = writeSource(
    "compound-list-branch-final",
    lines(
      "f() {",
      " a=",
      " if :; then",
      "  :",
      " else",
      "  :",
      " fi",
      " while :; do :; done",
      " b=",
      "}",
    ),
  );
  for (const output of assertIncrementalEqualsFresh(
    branchInitial,
    branchFinal,
    "insert-compound-list-loop",
    { byte: 40, deleteBytes: 0, insert: " while :; do :; done\n" },
  )) {
    assertCstRange(output, "0:0-9:1", "function_definition");
    assertCstRange(output, "0:4-9:1", "brace_group");
    assertCstDirectChildRange(
      output,
      "0:4-9:1",
      "brace_group",
      "0:5-9:0",
      "body: compound_list",
    );
    assertCstDirectChildRange(
      output,
      "0:5-9:0",
      "body: compound_list",
      "1:1-8:3",
      "body: term",
    );
    assertCstRange(output, "2:1-6:3", "if_clause");
    assertCstRange(output, "7:1-7:20", "while_clause");
    assertOccurrenceCount(output, "assignment: assignment_word", 2);
    assertCstRange(output, "1:1-1:3", "assignment: assignment_word");
    assertCstRange(output, "8:1-8:3", "assignment: assignment_word");
    assertCstRange(output, "0:0-10:0", "program");
    assertNotContains(output, "ERROR");
  }

  const caseBranchInitial = writeSource(
    "case-branch-initial",
    lines(
      "{",
      "  if :; then",
      "    :",
      "  else",
      "    :",
      "  fi",
      "  case x in",
      "    a) ;;",
      "    b) a= ;;",
      "  esac",
      "}",
    ),
  );
  const caseBranchFinal = writeSource(
    "case-branch-final",
    lines(
      "{",
      "  if :; then",
      "    :",
      "  else",
      "    :",
      "  fi",
      "  :",
      "  case x in",
      "    a) ;;",
      "    b) a= ;;",
      "  esac",
      "}",
    ),
  );
  for (const output of assertIncrementalEqualsFresh(
    caseBranchInitial,
    caseBranchFinal,
    "insert-command-before-case-branch",
    { byte: 39, deleteBytes: 0, insert: "  :\n" },
  )) {
    assertCstDirectChildRange(
      output,
      "0:1-11:0",
      "body: compound_list",
      "1:2-10:6",
      "body: term",
    );
    assertCstRange(output, "7:2-10:6", "case_clause");
    assertCstDirectChildRange(
      output,
      "7:2-10:6",
      "case_clause",
      "8:4-10:2",
      "items: case_list",
    );
    assertCstDirectChildRange(
      output,
      "8:4-10:2",
      "items: case_list",
      "9:4-10:2",
      "item: case_item",
    );
    assertCstDirectChildRange(
      output,
      "9:4-10:2",
      "item: case_item",
      "9:6-9:9",
      "body: compound_list",
    );
    assertCstDirectChildRange(
      output,
      "9:4-10:2",
      "item: case_item",
      "9:10-9:12",
      "terminator: dsemi `;;`",
    );
    assertCstDirectChildRange(
      output,
      "7:2-10:6",
      "case_clause",
      "10:2-10:6",
      "esac_keyword `esac`",
    );
    assertOccurrenceCount(output, "terminator: dsemi", 2);
    assertNotContains(output, "ERROR");
  }

  const compoundListInitial = writeSource(
    "compound-list-initial",
    lines(
      "f() {",
      "  before=",
      "  first ||",
      "    second",
      "  target=$(one) || recover",
      "}",
    ),
  );
  const compoundListFinal = writeSource(
    "compound-list-final",
    lines(
      "f() {",
      "  before=",
      "  first ||",
      "    second",
      "  targets=$(one) || recover",
      "}",
    ),
  );
  assertValid(compoundListFinal);
  assertIncrementalEqualsFresh(
    compoundListInitial,
    compoundListFinal,
    "compound-list-assignment-edit",
    { byte: 46, deleteBytes: 0, insert: "s" },
  );

  const caseItemInitial = writeSource(
    "case-item-initial",
    lines(
      "summarize() {",
      "  case value in",
      "    first) before ;;",
      "    second) condition ;;",
      "  esac",
      "}",
    ),
  );
  const caseItemFinal = writeSource(
    "case-item-final",
    lines(
      "summarize() {",
      "  case value in",
      "    first) before ;;",
      "    second) condition || invalid_input ;;",
      "  esac",
      "}",
    ),
  );
  assertValid(caseItemFinal);
  assertIncrementalEqualsFresh(
    caseItemInitial,
    caseItemFinal,
    "case-item-and-or-insertion",
    { byte: 73, deleteBytes: 0, insert: "|| invalid_input " },
  );
  assertIncrementalEqualsFresh(
    caseItemFinal,
    caseItemInitial,
    "case-item-and-or-deletion",
    { byte: 73, deleteBytes: 17, insert: "" },
  );

  const caseItemBoundaryInitial = writeSource(
    "case-item-boundary-initial",
    lines("case x in x) :\\", ";; esac"),
  );
  const caseItemBoundaryFinal = writeSource(
    "case-item-boundary-final",
    lines("case x in x) :\\", "\\", ";; esac"),
  );
  assertIncrementalEqualsFresh(
    caseItemBoundaryInitial,
    caseItemBoundaryFinal,
    "insert-second-case-item-boundary-continuation",
    { byte: 16, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    caseItemBoundaryFinal,
    caseItemBoundaryInitial,
    "delete-second-case-item-boundary-continuation",
    { byte: 16, deleteBytes: 2, insert: "" },
  );

  const caseBodyInitial = writeSource(
    "case-body-separator-initial",
    lines("case x in x)echo z;;esac"),
  );
  const caseBodyFinal = writeSource(
    "case-body-separator-final",
    lines("case x in x)echo \\", "z;;esac"),
  );
  assertIncrementalEqualsFresh(
    caseBodyInitial,
    caseBodyFinal,
    "insert-case-body-separator-continuation",
    { byte: 17, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    caseBodyFinal,
    caseBodyInitial,
    "delete-case-body-separator-continuation",
    { byte: 17, deleteBytes: 2, insert: "" },
  );

  const followingInitial = writeSource(
    "case-item-following-initial",
    lines("case x in x):;; y):;;esac"),
  );
  const followingFinal = writeSource(
    "case-item-following-final",
    lines("case x in x):;;\\", " y):;;esac"),
  );
  assertIncrementalEqualsFresh(
    followingInitial,
    followingFinal,
    "insert-case-item-following-continuation",
    { byte: 15, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    followingFinal,
    followingInitial,
    "delete-case-item-following-continuation",
    { byte: 15, deleteBytes: 2, insert: "" },
  );

  const emptyItemInitial = writeSource(
    "empty-case-item-initial",
    lines("case x in x):;;esac"),
  );
  const emptyItemFinal = writeSource(
    "empty-case-item-final",
    lines("case x in x);;esac"),
  );
  assertIncrementalEqualsFresh(
    emptyItemInitial,
    emptyItemFinal,
    "delete-empty-case-item-body",
    { byte: 12, deleteBytes: 1, insert: "" },
  );

  const reservedForInitial = writeSource(
    "reserved-for-word-initial",
    lines("for x in ordinary; do :; done"),
  );
  const reservedForFinal = writeSource(
    "reserved-for-word-final",
    lines("for x in fi; do :; done"),
  );
  assertIncrementalEqualsFresh(
    reservedForInitial,
    reservedForFinal,
    "replace-for-word-with-reserved-closer-spelling",
    { byte: 9, deleteBytes: 8, insert: "fi" },
  );

  const blankClosingInitial = writeSource(
    "case-ns-blank-closing-initial",
    lines("case x in<<", "a)", " esac"),
  );
  const blankClosingFinal = writeSource(
    "case-ns-blank-closing-final",
    lines("case x in", "a)", " esac"),
  );
  const blankClosingOutput = parseValidCst(blankClosingFinal);
  assertCstRange(blankClosingOutput, "1:0-2:1", "item: case_item_ns");
  assertIncrementalEqualsFresh(
    blankClosingInitial,
    blankClosingFinal,
    "delete-operator-before-case-ns-blank-closing",
    { byte: 9, deleteBytes: 2, insert: "" },
  );
});

test("sh: formal right-parenthesis ownership survives boundary continuations", () => {
  const logical = writeSource(
    "formal-right-parenthesis-logical",
    lines("(printf )", "after"),
  );
  const physical = writeSource(
    "formal-right-parenthesis-physical",
    lines("(printf \\", ")", "after"),
  );
  const logicalOutput = parseValidCst(logical);
  const physicalOutput = parseValidCst(physical);
  assertSameLogicalProjection(
    "formal right parenthesis boundary continuation",
    logicalOutput,
    physicalOutput,
  );
  assertCstRange(physicalOutput, "0:0-1:1", "subshell");
  assertCstRange(physicalOutput, "0:8-0:9", "line_continuation");
  assert.equal(continuationManifest(physicalOutput).length, 1);
  assertCstDirectChildRange(
    physicalOutput,
    "0:0-1:1",
    "subshell",
    "1:0-1:1",
    '")"',
  );
  assertCstRange(physicalOutput, "2:0-2:5", "command: complete_command");
  assertNotContains(physicalOutput, "ERROR");
  assertIncrementalEqualsFresh(
    logical,
    physical,
    "insert-formal-right-parenthesis-boundary-continuation",
    { byte: 8, deleteBytes: 0, insert: "\\\n" },
  );

  const repeatedLogical = writeSource(
    "formal-right-parenthesis-repeated-logical",
    lines("(printf  )", "after"),
  );
  const repeatedPhysical = writeSource(
    "formal-right-parenthesis-repeated-physical",
    lines("(printf \\", " \\", ")", "after"),
  );
  const repeatedLogicalOutput = parseValidCst(repeatedLogical);
  const repeatedPhysicalOutput = parseValidCst(repeatedPhysical);
  assertSameLogicalProjection(
    "formal right parenthesis repeated boundary continuations",
    repeatedLogicalOutput,
    repeatedPhysicalOutput,
  );
  assertCstRange(repeatedPhysicalOutput, "0:8-0:9", "line_continuation");
  assertCstRange(repeatedPhysicalOutput, "1:1-1:2", "line_continuation");
  assert.equal(continuationManifest(repeatedPhysicalOutput).length, 2);
  assertCstDirectChildRange(
    repeatedPhysicalOutput,
    "0:0-2:1",
    "subshell",
    "2:0-2:1",
    '")"',
  );
  assertCstRange(
    repeatedPhysicalOutput,
    "3:0-3:5",
    "command: complete_command",
  );
  assertNotContains(repeatedPhysicalOutput, "ERROR");
});

test("sh: command separators and continuation boundaries remain stable", () => {
  const operatorBoundaries = writeSource(
    "operator-boundaries",
    lines(
      "echo word\\",
      "  |next",
      "echo word\\",
      "  ||next",
      "echo word\\",
      "  &&next",
      "case x in pattern\\",
      "  |other) : ;; esac",
    ),
  );
  const operatorOutput = parseValidCst(operatorBoundaries);
  for (const [range, item] of [
    ["0:9-0:10", "line_continuation"],
    ["2:9-2:10", "line_continuation"],
    ["3:2-3:4", "operator: or_if"],
    ["4:9-4:10", "line_continuation"],
    ["5:2-5:4", "operator: and_if"],
    ["6:17-6:18", "line_continuation"],
  ]) {
    assertCstRange(operatorOutput, range, item);
  }
  assertNotContains(operatorOutput, "ERROR");

  const repeatedPipeInitial = writeSource(
    "repeated-pipe-boundary-initial",
    lines("first|next"),
  );
  const repeatedPipeFinal = writeSource(
    "repeated-pipe-boundary-final",
    lines("first\\", "\\", "  |next"),
  );
  const repeatedPipeOutput = parseValidCst(repeatedPipeFinal);
  assertCstRange(repeatedPipeOutput, "0:5-0:6", "line_continuation");
  assertCstRange(repeatedPipeOutput, "1:0-1:1", "line_continuation");
  assertNotContains(repeatedPipeOutput, "ERROR");
  assertIncrementalEqualsFresh(
    repeatedPipeInitial,
    repeatedPipeFinal,
    "insert-repeated-pipe-boundary-continuations",
    { byte: 5, deleteBytes: 0, insert: "\\\n\\\n  " },
  );
  assertIncrementalEqualsFresh(
    repeatedPipeFinal,
    repeatedPipeInitial,
    "delete-repeated-pipe-boundary-continuations",
    { byte: 5, deleteBytes: 6, insert: "" },
  );

  const closedAndOrContinuationInitial = writeSource(
    "closed-and-or-continuation-initial",
    lines("{ a && b; }"),
  );
  const closedAndOrContinuationFinal = writeSource(
    "closed-and-or-continuation-final",
    lines("{ a && \\", "b; }"),
  );
  const closedAndOrLogicalOutput = parseValidCst(
    closedAndOrContinuationInitial,
  );
  const closedAndOrPhysicalOutput = parseValidCst(closedAndOrContinuationFinal);
  assertSameLogicalProjection(
    "closed AND-OR continuation",
    closedAndOrLogicalOutput,
    closedAndOrPhysicalOutput,
  );
  assertCstRange(closedAndOrPhysicalOutput, "0:0-1:4", "brace_group");
  assertCstRange(closedAndOrPhysicalOutput, "0:4-0:6", "operator: and_if");
  assertCstRange(closedAndOrPhysicalOutput, "0:7-0:8", "line_continuation");
  assert.equal(continuationManifest(closedAndOrPhysicalOutput).length, 1);
  for (const recovery of ["ERROR", "MISSING", "_recovery"]) {
    assertNotContains(closedAndOrPhysicalOutput, recovery);
  }
  assertIncrementalEqualsFresh(
    closedAndOrContinuationInitial,
    closedAndOrContinuationFinal,
    "insert-closed-and-or-continuation",
    { byte: 7, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    closedAndOrContinuationFinal,
    closedAndOrContinuationInitial,
    "delete-closed-and-or-continuation",
    { byte: 7, deleteBytes: 2, insert: "" },
  );

  const compoundLayoutInitial = writeSource(
    "compound-layout-initial",
    lines("if { :; } \\", "then :; fi"),
  );
  const compoundLayoutFinal = writeSource(
    "compound-layout-final",
    lines("if { :; } \\", "\\", "then :; fi"),
  );
  assertIncrementalEqualsFresh(
    compoundLayoutInitial,
    compoundLayoutFinal,
    "insert-compound-layout-continuation",
    { byte: 12, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    compoundLayoutFinal,
    compoundLayoutInitial,
    "delete-compound-layout-continuation",
    { byte: 12, deleteBytes: 2, insert: "" },
  );

  const compoundSeparatorInitial = writeSource(
    "compound-separator-initial",
    lines("{ :; }"),
  );
  const compoundSeparatorFinal = writeSource(
    "compound-separator-final",
    lines("{ :\\", "; }"),
  );
  assertIncrementalEqualsFresh(
    compoundSeparatorInitial,
    compoundSeparatorFinal,
    "insert-compound-separator-continuation",
    { byte: 3, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    compoundSeparatorFinal,
    compoundSeparatorInitial,
    "delete-compound-separator-continuation",
    { byte: 3, deleteBytes: 2, insert: "" },
  );

  const forWordlistInitial = writeSource(
    "for-wordlist-initial",
    lines("for i in \\", "word; do :; done"),
  );
  const forWordlistFinal = writeSource(
    "for-wordlist-final",
    lines("for i in \\", "\\", "word; do :; done"),
  );
  assertIncrementalEqualsFresh(
    forWordlistInitial,
    forWordlistFinal,
    "insert-second-for-wordlist-continuation",
    { byte: 11, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    forWordlistFinal,
    forWordlistInitial,
    "delete-second-for-wordlist-continuation",
    { byte: 11, deleteBytes: 2, insert: "" },
  );

  const forFormalInitial = writeSource(
    "for-formal-initial",
    lines("for i in a; do :; done"),
  );
  const forFormalFinal = writeSource(
    "for-formal-final",
    lines("for i \\", "in a; do :; done"),
  );
  const forFormalOutput = parseValidCst(forFormalFinal);
  assertCstRange(forFormalOutput, "0:4-0:5", "name: name");
  assertCstRange(forFormalOutput, "0:6-0:7", "line_continuation");
  assertCstRange(forFormalOutput, "1:0-1:2", "in: in");
  assertNotContains(forFormalOutput, "ERROR");
  assertNotContains(forFormalOutput, "MISSING");
  assertIncrementalEqualsFresh(
    forFormalInitial,
    forFormalFinal,
    "insert-for-formal-continuation",
    { byte: 6, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    forFormalFinal,
    forFormalInitial,
    "delete-for-formal-continuation",
    { byte: 6, deleteBytes: 2, insert: "" },
  );

  const caseSubjectInitial = writeSource(
    "case-subject-initial",
    lines("case x \\", "in x) :;; esac"),
  );
  const caseSubjectFinal = writeSource(
    "case-subject-final",
    lines("case x \\", "\\", "in x) :;; esac"),
  );
  const caseSubjectOutput = parseValidCst(caseSubjectFinal);
  assertCstRange(caseSubjectOutput, "0:5-0:6", "word: word");
  assertCstRange(caseSubjectOutput, "0:7-0:8", "line_continuation");
  assertCstRange(caseSubjectOutput, "1:0-1:1", "line_continuation");
  assertCstRange(caseSubjectOutput, "2:0-2:2", "in: in");
  assertNotContains(caseSubjectOutput, "ERROR");
  assertNotContains(caseSubjectOutput, "MISSING");
  assertIncrementalEqualsFresh(
    caseSubjectInitial,
    caseSubjectFinal,
    "insert-second-case-subject-continuation",
    { byte: 9, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    caseSubjectFinal,
    caseSubjectInitial,
    "delete-second-case-subject-continuation",
    { byte: 9, deleteBytes: 2, insert: "" },
  );

  const boundaryPairs = [
    {
      edit: { byte: 4, deleteBytes: 0, insert: "\\\n" },
      final: lines("case\\", " x in esac"),
      initial: lines("case x in esac"),
      name: "case-keyword-continuation",
      removal: { byte: 4, deleteBytes: 2, insert: "" },
    },
    {
      edit: { byte: 9, deleteBytes: 0, insert: "\\\n  " },
      final: lines("echo word\\", "  ||next"),
      initial: lines("echo word||next"),
      name: "or-boundary-continuation",
      removal: { byte: 9, deleteBytes: 4, insert: "" },
    },
    {
      edit: { byte: 9, deleteBytes: 0, insert: "\\\n  " },
      final: lines("echo word\\", "  &&next"),
      initial: lines("echo word&&next"),
      name: "and-boundary-continuation",
      removal: { byte: 9, deleteBytes: 4, insert: "" },
    },
    {
      edit: { byte: 17, deleteBytes: 0, insert: "\\\n  " },
      final: lines("case x in pattern\\", "  |other) : ;; esac"),
      initial: lines("case x in pattern|other) : ;; esac"),
      name: "case-pattern-boundary-continuation",
      removal: { byte: 17, deleteBytes: 4, insert: "" },
    },
  ];
  for (const contract of boundaryPairs) {
    const initial = writeSource(`${contract.name}-initial`, contract.initial);
    const final = writeSource(`${contract.name}-final`, contract.final);
    assertIncrementalEqualsFresh(
      initial,
      final,
      `insert-${contract.name}`,
      contract.edit,
    );
    assertIncrementalEqualsFresh(
      final,
      initial,
      `delete-${contract.name}`,
      contract.removal,
    );
  }

  const backquoteEndInitial = writeSource(
    "backquote-end-initial",
    lines("echo `printf x`"),
  );
  const backquoteEndFinal = writeSource(
    "backquote-end-final",
    lines("echo `printf x\\", "`"),
  );
  const backquoteEndOutput = parseValidCst(backquoteEndFinal);
  assertCstRange(backquoteEndOutput, "0:5-1:1", "backquote_substitution");
  assertCstRange(backquoteEndOutput, "0:14-0:15", "line_continuation");
  assertCstRange(backquoteEndOutput, "1:0-1:1", '"\\`"');
  assertNotContains(backquoteEndOutput, "ERROR");
  assertIncrementalEqualsFresh(
    backquoteEndInitial,
    backquoteEndFinal,
    "insert-backquote-end-continuation",
    { byte: 14, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    backquoteEndFinal,
    backquoteEndInitial,
    "delete-backquote-end-continuation",
    { byte: 14, deleteBytes: 2, insert: "" },
  );

  const substitutionEndInitial = writeSource(
    "command-substitution-end-initial",
    lines("echo $(printf x)"),
  );
  const substitutionEndFinal = writeSource(
    "command-substitution-end-final",
    lines("echo $(printf x\\", ")"),
  );
  const substitutionEndOutput = parseValidCst(substitutionEndFinal);
  assertCstRange(substitutionEndOutput, "0:5-1:1", "command_substitution");
  assertCstRange(substitutionEndOutput, "0:15-0:16", "line_continuation");
  assertCstRange(substitutionEndOutput, "1:0-1:1", '")"');
  assertNotContains(substitutionEndOutput, "ERROR");
  assertIncrementalEqualsFresh(
    substitutionEndInitial,
    substitutionEndFinal,
    "insert-command-substitution-end-continuation",
    { byte: 15, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    substitutionEndFinal,
    substitutionEndInitial,
    "delete-command-substitution-end-continuation",
    { byte: 15, deleteBytes: 2, insert: "" },
  );

  const functionLayoutInitial = writeSource(
    "function-layout-initial",
    lines(
      "f() {",
      " before",
      " while :; do :; done",
      " value=1",
      " after",
      "}",
    ),
  );
  const functionLayoutFinal = writeSource(
    "function-layout-final",
    lines(
      "f() {",
      " before",
      " while :; do",
      "  :",
      " done",
      " value=1",
      " after",
      "}",
    ),
  );
  for (const output of assertIncrementalEqualsFresh(
    functionLayoutInitial,
    functionLayoutFinal,
    "expand-function-loop-layout",
    { byte: 25, deleteBytes: 5, insert: "o\n  :\n " },
  )) {
    assertCstRange(output, "0:0-7:1", "function_definition");
    assertCstRange(output, "2:1-4:5", "while_clause");
    assertCstRange(output, "5:1-5:8", "assignment_word");
    assertNotContains(output, "ERROR");
  }
});

test("sh: trailing blanks before separating newlines stay layout", () => {
  const blankSeparatorsInitial = writeSource(
    "trailing-blank-separators-initial",
    lines("first one", "second two", "third three"),
  );
  const blankSeparatorsFinal = writeSource(
    "trailing-blank-separators-final",
    lines("first one ", "second two\t", "third three"),
  );
  const blankSeparatorsOutput = parseValidCst(blankSeparatorsFinal);
  assertCstRange(blankSeparatorsOutput, "0:0-0:9", "command: complete_command");
  assertCstRange(blankSeparatorsOutput, "0:9-1:0", "separator: newline_list");
  assertCstRange(
    blankSeparatorsOutput,
    "1:0-1:10",
    "command: complete_command",
  );
  assertCstRange(blankSeparatorsOutput, "1:10-2:0", "separator: newline_list");
  assertCstRange(
    blankSeparatorsOutput,
    "2:0-2:11",
    "command: complete_command",
  );
  for (const recovery of ["ERROR", "MISSING", "_recovery"]) {
    assertNotContains(blankSeparatorsOutput, recovery);
  }
  assertSameLogicalProjection(
    "trailing blanks before separating newlines",
    parseValidCst(blankSeparatorsInitial),
    blankSeparatorsOutput,
  );
  assertIncrementalEqualsFresh(
    blankSeparatorsInitial,
    blankSeparatorsFinal,
    "insert-trailing-blank-separators",
    { byte: 9, deleteBytes: 0, insert: " " },
    { byte: 21, deleteBytes: 0, insert: "\t" },
  );
  assertIncrementalEqualsFresh(
    blankSeparatorsFinal,
    blankSeparatorsInitial,
    "delete-trailing-blank-separators",
    { byte: 9, deleteBytes: 1, insert: "" },
    { byte: 20, deleteBytes: 1, insert: "" },
  );

  const blankTrailingOnly = writeSource(
    "trailing-blank-final-line",
    lines("first one "),
  );
  const blankThenCommand = writeSource(
    "trailing-blank-then-command",
    lines("first one ", "second two"),
  );
  assertIncrementalEqualsFresh(
    blankTrailingOnly,
    blankThenCommand,
    "append-command-after-trailing-blank",
    { byte: 11, deleteBytes: 0, insert: "second two\n" },
  );
  assertIncrementalEqualsFresh(
    blankThenCommand,
    blankTrailingOnly,
    "delete-command-after-trailing-blank",
    { byte: 11, deleteBytes: 11, insert: "" },
  );

  const blankIfBodyInitial = writeSource(
    "trailing-blank-if-body-initial",
    lines("if :; then", "first one", "second two", "fi"),
  );
  const blankIfBodyFinal = writeSource(
    "trailing-blank-if-body-final",
    lines("if :; then", "first one ", "second two ", "fi"),
  );
  const blankIfBodyOutput = parseValidCst(blankIfBodyFinal);
  assertCstRange(blankIfBodyOutput, "1:9-2:0", "separator: separator");
  assertCstRange(blankIfBodyOutput, "2:10-3:0", "terminator: separator");
  assertCstRange(blankIfBodyOutput, "3:0-3:2", "fi_keyword");
  for (const recovery of ["ERROR", "MISSING", "_recovery"]) {
    assertNotContains(blankIfBodyOutput, recovery);
  }
  assertSameLogicalProjection(
    "trailing blanks inside an if body",
    parseValidCst(blankIfBodyInitial),
    blankIfBodyOutput,
  );
  assertIncrementalEqualsFresh(
    blankIfBodyInitial,
    blankIfBodyFinal,
    "insert-trailing-blank-if-body",
    { byte: 20, deleteBytes: 0, insert: " " },
    { byte: 32, deleteBytes: 0, insert: " " },
  );

  const blankRecoveryInitial = writeSource(
    "trailing-blank-recovery-initial",
    lines("first one", "fi"),
  );
  const blankRecoveryFinal = writeSource(
    "trailing-blank-recovery-final",
    lines("first one ", "fi"),
  );
  parseRecoveryAfterEdits(
    blankRecoveryInitial,
    blankRecoveryFinal,
    "insert-trailing-blank-before-stray-closer",
    { byte: 9, deleteBytes: 0, insert: " " },
  );

  const blankHereDocumentInitial = writeSource(
    "trailing-blank-here-document-initial",
    lines("cat <<END", "body", "END", "second"),
  );
  const blankHereDocumentFinal = writeSource(
    "trailing-blank-here-document-final",
    lines("cat <<END ", "body", "END", "second"),
  );
  const blankHereDocumentOutput = parseValidCst(blankHereDocumentFinal);
  assertCstRange(blankHereDocumentOutput, "0:9-3:0", "here_document_sequence");
  assertNotContains(blankHereDocumentOutput, "ERROR");
  assertIncrementalEqualsFresh(
    blankHereDocumentInitial,
    blankHereDocumentFinal,
    "insert-trailing-blank-before-here-document",
    { byte: 9, deleteBytes: 0, insert: " " },
  );
  assertIncrementalEqualsFresh(
    blankHereDocumentFinal,
    blankHereDocumentInitial,
    "delete-trailing-blank-before-here-document",
    { byte: 9, deleteBytes: 1, insert: "" },
  );
});

test("sh: closing layout owns trailing blanks before a continued closer", () => {
  const subshellInitial = writeSource(
    "closing-subshell-initial",
    lines("(echo a \\", ")"),
  );
  const subshellFinal = writeSource(
    "closing-subshell-final",
    lines("(echo a \\", "b )"),
  );
  assertIncrementalEqualsFresh(
    subshellInitial,
    subshellFinal,
    "insert-word-before-continued-subshell-closer",
    { byte: 10, deleteBytes: 0, insert: "b " },
  );

  const tabInitial = writeSource(
    "closing-subshell-tab-initial",
    lines("(echo a\t\\", ")"),
  );
  const tabFinal = writeSource(
    "closing-subshell-tab-final",
    lines("(echo a\t\\", "b )"),
  );
  assertIncrementalEqualsFresh(
    tabInitial,
    tabFinal,
    "insert-word-before-tab-continued-subshell-closer",
    { byte: 10, deleteBytes: 0, insert: "b " },
  );

  const nestedInitial = writeSource(
    "closing-subshell-nested-initial",
    lines("((echo a \\", "))"),
  );
  const nestedFinal = writeSource(
    "closing-subshell-nested-final",
    lines("((echo a \\", "b ))"),
  );
  assertIncrementalEqualsFresh(
    nestedInitial,
    nestedFinal,
    "insert-word-before-nested-subshell-closer",
    { byte: 11, deleteBytes: 0, insert: "b " },
  );
});

test("sh: terms own trailing layout that runs to the end of input", () => {
  const continuationInitial = writeSource(
    "trailing-layout-continuation-initial",
    "\n\\\n\\\n\necho\n\\\n\\\n\n",
  );
  const continuationFinal = writeSource(
    "trailing-layout-continuation-final",
    "\n\n\n\\\n\\\n\necho\n\\\n\\\n\\\\\n\n\n",
  );
  assertIncrementalEqualsFresh(
    continuationInitial,
    continuationFinal,
    "trailing-layout-continuation",
    { byte: 1, deleteBytes: 0, insert: "\n\n" },
    { byte: 17, deleteBytes: 0, insert: "\\\n" },
    { byte: 18, deleteBytes: 0, insert: "\\\n" },
  );

  const blankLineInitial = writeSource(
    "trailing-layout-blank-line-initial",
    "\n\\\n\\\n\necho\n\\\n\\\n\n",
  );
  const blankLineFinal = writeSource(
    "trailing-layout-blank-line-final",
    "\n\\\n\\\n\n\\\n\necho\n\\&\n\\\n\n",
  );
  assertIncrementalEqualsFresh(
    blankLineInitial,
    blankLineFinal,
    "trailing-layout-blank-line",
    { byte: 6, deleteBytes: 0, insert: "\\\n\n" },
    { byte: 19, deleteBytes: 0, insert: "" },
    { byte: 15, deleteBytes: 0, insert: "&" },
  );
});

test("sh: closed commands own blank-led trailing continuation layout", () => {
  const groupInitial = writeSource(
    "closed-group-trailing-initial",
    lines("{ a; }"),
  );
  const groupFinal = writeSource(
    "closed-group-trailing-final",
    "{ a; } \\\n\n",
  );
  assertIncrementalEqualsFresh(
    groupInitial,
    groupFinal,
    "closed-group-trailing",
    { byte: 6, deleteBytes: 0, insert: " \\\n" },
  );

  const assignmentInitial = writeSource(
    "assignment-trailing-initial",
    lines("a=b"),
  );
  const assignmentFinal = writeSource(
    "assignment-trailing-final",
    "a=b \\\n\n",
  );
  assertIncrementalEqualsFresh(
    assignmentInitial,
    assignmentFinal,
    "assignment-trailing",
    { byte: 3, deleteBytes: 0, insert: " \\\n" },
  );
});

test("sh: a continuation before a blank line keeps a compound-list closer reachable", () => {
  for (const [name, source] of [
    ["if", "if true; then : \\\n\nfi\n"],
    ["while", "while true; do : \\\n\ndone\n"],
    ["for", "for x in a; do : \\\n\ndone\n"],
    ["case-item", "case x in a) : \\\n\n;; esac\n"],
    ["case-item-ns", "case x in a) : \\\n\nesac\n"],
    ["brace", "{ : \\\n\n}\n"],
    ["subshell", "( : \\\n\n)\n"],
    ["function", "f() { : \\\n\n}\n"],
    ["condition", "if : \\\n\nthen :; fi\n"],
    ["for-do", "for x in a \\\n\ndo :; done\n"],
  ]) {
    assertValid(writeSource(`compound-closer-${name}`, source), name);
  }

  assertSameLogicalProjection(
    "spaced and glued continuation closers share a public node structure",
    parseValidCst(
      writeSource("compound-closer-spaced", "if true; then : \\\n\nfi\n"),
    ),
    parseValidCst(
      writeSource("compound-closer-glued", "if true; then :\\\n\nfi\n"),
    ),
  );

  const initial = writeSource(
    "compound-closer-initial",
    lines("if true; then", ":", "fi"),
  );
  const final = writeSource(
    "compound-closer-final",
    "if true; then\n: \\\n\nfi\n",
  );
  assertIncrementalEqualsFresh(initial, final, "compound-closer", {
    byte: 15,
    deleteBytes: 0,
    insert: " \\\n",
  });
});

test("sh: an elif consequence owns the continued layout before its else", () => {
  const withElse = writeSource(
    "elif-continued-else",
    "if a; then b; elif c; then d; \\\n else e; fi\n",
  );
  const withCommand = writeSource(
    "elif-continued-command",
    "if a; then b; elif c; then d; \\\n elsXe e; fi\n",
  );
  assertIncrementalEqualsFresh(withElse, withCommand, "elif-continued-else", {
    byte: 36,
    deleteBytes: 0,
    insert: "X",
  });
  assertIncrementalEqualsFresh(
    withCommand,
    withElse,
    "elif-continued-else-restored",
    { byte: 36, deleteBytes: 1, insert: "" },
  );
});

test("sh: word, pipeline, parameter, and arithmetic categories survive edits", () => {
  for (const fixture of [
    {
      name: "separate-pipeline-negation-from-word",
      initial: "!foo\n",
      final: "! foo\n",
      edit: { byte: 1, deleteBytes: 0, insert: " " },
      reverse: { byte: 1, deleteBytes: 1, insert: "" },
      initialBangCount: 0,
    },
    {
      name: "move-pipeline-negation-out-of-command-suffix",
      initial: "echo ! foo\n",
      final: "! foo\n",
      edit: { byte: 0, deleteBytes: 5, insert: "" },
      reverse: { byte: 0, deleteBytes: 0, insert: "echo " },
      initialBangCount: 0,
    },
    {
      name: "continue-layout-after-pipeline-negation",
      initial: "! :\n",
      final: "!\\\n :\n",
      edit: { byte: 1, deleteBytes: 0, insert: "\\\n" },
      reverse: { byte: 1, deleteBytes: 2, insert: "" },
      initialBangCount: 1,
    },
  ]) {
    const initial = writeSource(`${fixture.name}-initial`, fixture.initial);
    const final = writeSource(`${fixture.name}-final`, fixture.final);
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      fixture.name,
      fixture.edit,
    )) {
      assertCstRange(output, "0:0-0:1", "negation: bang");
    }
    for (const output of assertIncrementalEqualsFresh(
      final,
      initial,
      `reverse-${fixture.name}`,
      fixture.reverse,
    )) {
      assertOccurrenceCount(output, "negation: bang", fixture.initialBangCount);
    }
  }

  const descriptorInitial = writeSource(
    "descriptor-initial",
    lines("<input 2x>output"),
  );
  const descriptorFinal = writeSource(
    "descriptor-final",
    lines("<input 2>output"),
  );
  assertIncrementalEqualsFresh(
    descriptorInitial,
    descriptorFinal,
    "descriptor-after-word-edit",
    { byte: 8, deleteBytes: 1, insert: "" },
  );

  const parameterTextInitial = writeSource(
    "parameter-text-initial",
    lines("printf x$%"),
  );
  const parameterTextFinal = writeSource(
    "parameter-text-final",
    lines("printf x$x"),
  );
  assertIncrementalEqualsFresh(
    parameterTextInitial,
    parameterTextFinal,
    "parameter-text-to-expansion",
    { byte: 9, deleteBytes: 1, insert: "x" },
  );
  assertIncrementalEqualsFresh(
    parameterTextFinal,
    parameterTextInitial,
    "parameter-expansion-to-text",
    { byte: 9, deleteBytes: 1, insert: "%" },
  );

  const parameterUnquoted = writeSource(
    "parameter-context-unquoted",
    lines("printf $" + "{x:-*.js}"),
  );
  const parameterQuoted = writeSource(
    "parameter-context-quoted",
    lines('printf "$' + '{x:-*.js}"'),
  );
  const parameterPattern = writeSource(
    "parameter-context-pattern",
    lines('printf "$' + '{x##*.js}"'),
  );
  assertIncrementalEqualsFresh(
    parameterUnquoted,
    parameterQuoted,
    "insert-parameter-outer-quotes",
    { byte: 7, deleteBytes: 0, insert: '"' },
    { byte: 18, deleteBytes: 0, insert: '"' },
  );
  assertIncrementalEqualsFresh(
    parameterQuoted,
    parameterUnquoted,
    "delete-parameter-outer-quotes",
    { byte: 7, deleteBytes: 1, insert: "" },
    { byte: 17, deleteBytes: 1, insert: "" },
  );
  assertIncrementalEqualsFresh(
    parameterQuoted,
    parameterPattern,
    "parameter-value-to-pattern-context",
    { byte: 11, deleteBytes: 2, insert: "##" },
  );
  assertIncrementalEqualsFresh(
    parameterPattern,
    parameterQuoted,
    "parameter-pattern-to-value-context",
    { byte: 11, deleteBytes: 2, insert: ":-" },
  );

  const numericInitial = writeSource(
    "numeric-category-initial",
    lines('printf "$' + '{00}"'),
  );
  const numericFinal = writeSource(
    "numeric-category-final",
    lines('printf "$' + '{01}"'),
  );
  assertIncrementalEqualsFresh(
    numericInitial,
    numericFinal,
    "numeric-source-to-positional-parameter",
    { byte: 11, deleteBytes: 1, insert: "1" },
  );
  assertIncrementalEqualsFresh(
    numericFinal,
    numericInitial,
    "positional-parameter-to-numeric-source",
    { byte: 11, deleteBytes: 1, insert: "0" },
  );

  const arithmeticCategoryInitial = writeSource(
    "arithmetic-category-initial",
    lines(': "$((a | b && c))"'),
  );
  const arithmeticCategoryFinal = writeSource(
    "arithmetic-category-final",
    lines(': "$((a || b && c))"'),
  );
  assertIncrementalEqualsFresh(
    arithmeticCategoryInitial,
    arithmeticCategoryFinal,
    "insert-arithmetic-operator-category-character",
    { byte: 9, deleteBytes: 0, insert: "|" },
  );
  assertIncrementalEqualsFresh(
    arithmeticCategoryFinal,
    arithmeticCategoryInitial,
    "delete-arithmetic-operator-category-character",
    { byte: 9, deleteBytes: 1, insert: "" },
  );

  const missingOperand = writeSource(
    "arithmetic-missing-operand",
    lines(': "$((1 +\\', '))"'),
  );
  const missingOperandOutput = runParse({
    description: "arithmetic missing operand after continuation",
    source: missingOperand,
  }).output;
  assertContains(missingOperandOutput, "command_substitution");
  assertContains(missingOperandOutput, "subshell");
  assertNotContains(missingOperandOutput, "arithmetic_expansion");
  assertCstRange(missingOperandOutput, "0:9-0:10", "line_continuation");
  assert.equal(continuationManifest(missingOperandOutput).length, 1);
});

test("sh: tilde, assignment, and compound-tail classifications remain stable", () => {
  const tildePercentInitial = writeSource(
    "tilde-percent-initial",
    lines(": ~alice/x"),
  );
  const tildePercentFinal = writeSource(
    "tilde-percent-final",
    lines(": ~alice%/x"),
  );
  const [, tildePercentOutput] = assertIncrementalEqualsFresh(
    tildePercentInitial,
    tildePercentFinal,
    "insert-percent-in-literal-tilde-user",
    { byte: 8, deleteBytes: 0, insert: "%" },
  );
  assertIncrementalEqualsFresh(
    tildePercentFinal,
    tildePercentInitial,
    "delete-percent-from-literal-tilde-user",
    { byte: 8, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:2-0:9", "tilde_expansion"],
    ["0:3-0:9", "user: tilde_user"],
    ["0:3-0:9", "literal"],
    ["0:9-0:11", "literal `/x`"],
  ]) {
    assertCstRange(tildePercentOutput, range, item);
  }

  const assignmentPercentInitial = writeSource(
    "tilde-assignment-percent-initial",
    lines("A=~alice:x :"),
  );
  const assignmentPercentFinal = writeSource(
    "tilde-assignment-percent-final",
    lines("A=~alice%:x :"),
  );
  const [, assignmentPercentOutput] = assertIncrementalEqualsFresh(
    assignmentPercentInitial,
    assignmentPercentFinal,
    "insert-percent-before-assignment-tilde-colon",
    { byte: 8, deleteBytes: 0, insert: "%" },
  );
  assertIncrementalEqualsFresh(
    assignmentPercentFinal,
    assignmentPercentInitial,
    "delete-percent-before-assignment-tilde-colon",
    { byte: 8, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:2-0:11", "value: assignment_value"],
    ["0:2-0:9", "tilde_expansion"],
    ["0:3-0:9", "user: tilde_user"],
    ["0:9-0:11", "literal `:x`"],
  ]) {
    assertCstRange(assignmentPercentOutput, range, item);
  }

  const parameterPercentInitial = writeSource(
    "tilde-parameter-percent-initial",
    lines(": $" + "{v:-~alice/x}"),
  );
  const parameterPercentFinal = writeSource(
    "tilde-parameter-percent-final",
    lines(": $" + "{v:-~alice%/x}"),
  );
  const [, parameterPercentOutput] = assertIncrementalEqualsFresh(
    parameterPercentInitial,
    parameterPercentFinal,
    "insert-percent-in-parameter-word-tilde-user",
    { byte: 13, deleteBytes: 0, insert: "%" },
  );
  assertIncrementalEqualsFresh(
    parameterPercentFinal,
    parameterPercentInitial,
    "delete-percent-from-parameter-word-tilde-user",
    { byte: 13, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:2-0:17", "parameter_expansion"],
    ["0:7-0:16", "word: parameter_word"],
    ["0:7-0:14", "tilde_expansion"],
    ["0:8-0:14", "user: tilde_user"],
    ["0:14-0:16", "literal `/x`"],
    ["0:16-0:17", '"}"'],
  ]) {
    assertCstRange(parameterPercentOutput, range, item);
  }

  const nestedUserInitial = writeSource(
    "tilde-nested-user-initial",
    lines(': ~"$(echo ab)"/x'),
  );
  const nestedUserFinal = writeSource(
    "tilde-nested-user-final",
    lines(': ~"$(echo a/b)"/x'),
  );
  const [, nestedUserOutput] = assertIncrementalEqualsFresh(
    nestedUserInitial,
    nestedUserFinal,
    "insert-slash-in-nested-tilde-user-substitution",
    { byte: 12, deleteBytes: 0, insert: "/" },
  );
  assertIncrementalEqualsFresh(
    nestedUserFinal,
    nestedUserInitial,
    "delete-slash-from-nested-tilde-user-substitution",
    { byte: 12, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:2-0:3", "literal `~`"],
    ["0:3-0:16", "double_quoted"],
    ["0:4-0:15", "command_substitution"],
    ["0:11-0:14", "literal `a/b`"],
    ["0:16-0:18", "literal `/x`"],
  ]) {
    assertCstRange(nestedUserOutput, range, item);
  }

  for (const [initial, final, delimiter] of [
    [": ~[ab]", ": ~[a/b]", "/"],
    ["x=~[ab]", "x=~[a:b]", ":"],
  ]) {
    const initialSource = writeSource("tilde-bracket-initial", lines(initial));
    const finalSource = writeSource("tilde-bracket-final", lines(final));
    assertIncrementalEqualsFresh(
      initialSource,
      finalSource,
      "insert-tilde-bracket-delimiter",
      { byte: 5, deleteBytes: 0, insert: delimiter },
    );
    assertIncrementalEqualsFresh(
      finalSource,
      initialSource,
      "remove-tilde-bracket-delimiter",
      { byte: 5, deleteBytes: 1, insert: "" },
    );
  }

  const assignmentBoundaryInitial = writeSource(
    "assignment-boundary-initial",
    lines("name=value command"),
  );
  const assignmentBoundaryFinal = writeSource(
    "assignment-boundary-final",
    lines("name=value\\", " command"),
  );
  const assignmentBoundaryOutput = parseValidCst(assignmentBoundaryFinal);
  assertOccurrenceCount(
    assignmentBoundaryOutput,
    "assignment: assignment_word",
    1,
  );
  assertCstRange(
    assignmentBoundaryOutput,
    "0:5-0:10",
    "value: assignment_value",
  );
  assertCstRange(assignmentBoundaryOutput, "0:10-0:11", "line_continuation");
  assertNotContains(assignmentBoundaryOutput, "ERROR");
  assertIncrementalEqualsFresh(
    assignmentBoundaryInitial,
    assignmentBoundaryFinal,
    "insert-assignment-boundary-continuation",
    { byte: 10, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    assignmentBoundaryFinal,
    assignmentBoundaryInitial,
    "delete-assignment-boundary-continuation",
    { byte: 10, deleteBytes: 2, insert: "" },
  );

  const assignmentNewlineInitial = writeSource(
    "assignment-newline-initial",
    lines("x=a"),
  );
  const assignmentNewlineFinal = writeSource(
    "assignment-newline-final",
    lines("x=a\\", ""),
  );
  const assignmentNewlineOutput = parseValidCst(assignmentNewlineFinal);
  assertOccurrenceCount(
    assignmentNewlineOutput,
    "assignment: assignment_word",
    1,
  );
  assertCstRange(assignmentNewlineOutput, "0:2-0:3", "value: assignment_value");
  assertCstRange(assignmentNewlineOutput, "0:3-0:4", "line_continuation");
  assertCstRange(assignmentNewlineOutput, "1:0-2:0", "trailing: linebreak");
  assertNotContains(assignmentNewlineOutput, "name: cmd_name");
  assertNotContains(assignmentNewlineOutput, "ERROR");
  assertNotContains(assignmentNewlineOutput, "MISSING");
  assertIncrementalEqualsFresh(
    assignmentNewlineInitial,
    assignmentNewlineFinal,
    "insert-assignment-newline-continuation",
    { byte: 3, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    assignmentNewlineFinal,
    assignmentNewlineInitial,
    "delete-assignment-newline-continuation",
    { byte: 3, deleteBytes: 2, insert: "" },
  );

  const compoundTailInitial = writeSource(
    "compound-tail-initial",
    lines("(:)&", "child_pid=$!"),
  );
  const compoundTailFinal = writeSource(
    "compound-tail-final",
    lines("(:) &", "child_pid=$!"),
  );
  for (const output of assertIncrementalEqualsFresh(
    compoundTailInitial,
    compoundTailFinal,
    "insert-layout-before-asynchronous-separator",
    { byte: 3, deleteBytes: 0, insert: " " },
  )) {
    assertCstRange(output, "0:0-0:3", "subshell");
    assertCstRange(output, "0:4-0:5", "separator_op");
    assertCstRange(output, "1:0-1:12", "command: complete_command");
    assertNotContains(output, "ERROR");
  }
});

test("sh: substitution, redirection, and token boundaries retain ownership", () => {
  const assignmentInitial = writeSource(
    "backquote-assignment-initial",
    lines("worker() {", "  :", "}", 'result="`printf nested`"'),
  );
  const assignmentFinal = writeSource(
    "backquote-assignment-final",
    lines("worker() {", "  :", "}", "result=`printf nested`"),
  );
  assertIncrementalEqualsFresh(
    assignmentInitial,
    assignmentFinal,
    "remove-double-quotes-around-assignment-backquote",
    { byte: 24, deleteBytes: 1, insert: "" },
    { byte: 39, deleteBytes: 1, insert: "" },
  );

  const substitutionLayoutInitial = writeSource(
    "command-substitution-layout-initial",
    lines("echo $(first;)"),
  );
  const substitutionLayoutFinal = writeSource(
    "command-substitution-layout-final",
    lines("echo $(first; )"),
  );
  assertIncrementalEqualsFresh(
    substitutionLayoutInitial,
    substitutionLayoutFinal,
    "insert-layout-before-command-substitution-closer",
    { byte: 13, deleteBytes: 0, insert: " " },
  );

  const backquoteLayoutInitial = writeSource(
    "backquote-layout-initial",
    lines("echo `first;`"),
  );
  const backquoteLayoutFinal = writeSource(
    "backquote-layout-final",
    lines("echo `first; `"),
  );
  assertIncrementalEqualsFresh(
    backquoteLayoutInitial,
    backquoteLayoutFinal,
    "insert-layout-before-backquote-closer",
    { byte: 12, deleteBytes: 0, insert: " " },
  );

  const redirectedCompoundWithout = writeSource(
    "redirected-compound-without-separator",
    lines(': "$({ :; }>g)"'),
  );
  const redirectedCompoundWith = writeSource(
    "redirected-compound-with-separator",
    lines(': "$({ :; }>g;)"'),
  );
  assertIncrementalEqualsFresh(
    redirectedCompoundWithout,
    redirectedCompoundWith,
    "insert-separator-after-redirected-compound-command",
    { byte: 13, deleteBytes: 0, insert: ";" },
  );
  const [, redirectedCompoundOutput] = assertIncrementalEqualsFresh(
    redirectedCompoundWith,
    redirectedCompoundWithout,
    "delete-separator-after-redirected-compound-command",
    { byte: 13, deleteBytes: 1, insert: "" },
  );
  assertCstRange(redirectedCompoundOutput, "0:3-0:14", "command_substitution");
  assertCstRange(
    redirectedCompoundOutput,
    "0:5-0:13",
    "command: complete_command",
  );
  assertCstRange(
    redirectedCompoundOutput,
    "0:5-0:11",
    "body: compound_command",
  );
  assertCstRange(
    redirectedCompoundOutput,
    "0:11-0:13",
    "redirects: redirect_list",
  );
  assertCstDirectChildRange(
    redirectedCompoundOutput,
    "0:3-0:14",
    "command_substitution",
    "0:13-0:14",
    '")"',
  );
  assertNotContains(redirectedCompoundOutput, "recovery");

  const redirectedFunctionWithout = writeSource(
    "redirected-function-without-separator",
    lines(': "$(f(){ :; }>g)"'),
  );
  const redirectedFunctionWith = writeSource(
    "redirected-function-with-separator",
    lines(': "$(f(){ :; }>g;)"'),
  );
  assertIncrementalEqualsFresh(
    redirectedFunctionWithout,
    redirectedFunctionWith,
    "insert-separator-after-redirected-function",
    { byte: 16, deleteBytes: 0, insert: ";" },
  );
  const [, redirectedFunctionOutput] = assertIncrementalEqualsFresh(
    redirectedFunctionWith,
    redirectedFunctionWithout,
    "delete-separator-after-redirected-function",
    { byte: 16, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:3-0:17", "command_substitution"],
    ["0:5-0:16", "body: function_definition"],
    ["0:8-0:16", "body: function_body"],
    ["0:8-0:14", "body: compound_command"],
    ["0:14-0:16", "redirects: redirect_list"],
  ]) {
    assertCstRange(redirectedFunctionOutput, range, item);
  }
  assertCstDirectChildRange(
    redirectedFunctionOutput,
    "0:3-0:17",
    "command_substitution",
    "0:16-0:17",
    '")"',
  );
  assertNotContains(redirectedFunctionOutput, "recovery");

  const redirectTargetInitial = writeSource(
    "redirect-target-word-initial",
    lines("<2>x"),
  );
  const redirectTargetFinal = writeSource(
    "redirect-target-word-final",
    lines('<""2>x'),
  );
  assertIncrementalEqualsFresh(
    redirectTargetInitial,
    redirectTargetFinal,
    "insert-empty-quote-before-redirect-target-digit",
    { byte: 1, deleteBytes: 0, insert: '""' },
  );

  const braceWordContinuationInitial = writeSource(
    "brace-word-continuation-initial",
    lines("{a}>x"),
  );
  const braceWordContinuationFinal = writeSource(
    "brace-word-continuation-final",
    lines("{a}\\", ">x"),
  );
  const braceWordContinuationOutput = parseValidCst(braceWordContinuationFinal);
  assertCstRange(braceWordContinuationOutput, "0:0-0:3", "word");
  assertCstRange(braceWordContinuationOutput, "0:3-0:4", "line_continuation");
  assertCstDirectChildRange(
    braceWordContinuationOutput,
    "1:0-1:2",
    "body: io_file",
    "1:0-1:1",
    '">"',
  );
  assertNotContains(braceWordContinuationOutput, "io_location");
  assertIncrementalEqualsFresh(
    braceWordContinuationInitial,
    braceWordContinuationFinal,
    "insert-continuation-after-brace-word",
    { byte: 3, deleteBytes: 0, insert: "\\\n" },
  );

  const functionCloserInitial = writeSource(
    "function-outer-closer-initial",
    lines("{ f()(:); }"),
  );
  const functionCloserFinal = writeSource(
    "function-outer-closer-final",
    lines("{ f()(:) }"),
  );
  assertIncrementalEqualsFresh(
    functionCloserInitial,
    functionCloserFinal,
    "delete-separator-before-function-outer-closer",
    { byte: 8, deleteBytes: 1, insert: "" },
  );

  const outerSubshellInitial = writeSource(
    "recovery-enclosing-subshell-initial",
    lines("(if x; then y; fi); next"),
  );
  const outerSubshellFinal = writeSource(
    "recovery-enclosing-subshell-final",
    lines("(if x; then y); next"),
  );
  parseRecoveryAfterEdits(
    outerSubshellInitial,
    outerSubshellFinal,
    "delete-inner-fi-before-subshell-closer",
    { byte: 13, deleteBytes: 4, insert: "" },
  );

  const outerBackquoteInitial = writeSource(
    "recovery-enclosing-backquote-initial",
    lines("echo `if x; then y; fi`; next"),
  );
  const outerBackquoteFinal = writeSource(
    "recovery-enclosing-backquote-final",
    lines("echo `if x; then y`; next"),
  );
  parseRecoveryAfterEdits(
    outerBackquoteInitial,
    outerBackquoteFinal,
    "delete-inner-fi-before-backquote-closer",
    { byte: 18, deleteBytes: 4, insert: "" },
  );

  const interiorBlankInitial = writeSource(
    "substitution-interior-blank-initial",
    lines("x=$(", "echo hi)"),
  );
  const interiorBlankFinal = writeSource(
    "substitution-interior-blank-final",
    lines("x=$(", " echo hi)"),
  );
  assertIncrementalEqualsFresh(
    interiorBlankInitial,
    interiorBlankFinal,
    "substitution-interior-blank-insert",
    { byte: 5, deleteBytes: 0, insert: " " },
  );
  assertIncrementalEqualsFresh(
    interiorBlankFinal,
    interiorBlankInitial,
    "substitution-interior-blank-delete",
    { byte: 5, deleteBytes: 1, insert: "" },
  );

  const parameterDelimiterInitial = writeSource(
    "parameter-delimiter-initial",
    lines("printf x%"),
  );
  const parameterDelimiterFinal = writeSource(
    "parameter-delimiter-final",
    lines("printf x$x"),
  );
  assertIncrementalEqualsFresh(
    parameterDelimiterInitial,
    parameterDelimiterFinal,
    "parameter-delimiter",
    { byte: 8, deleteBytes: 1, insert: "$x" },
  );

  const literalDollar = writeSource("literal-dollar", lines("printf $"));
  const bracedExpansion = writeSource(
    "braced-expansion",
    lines("printf $" + "{x}"),
  );
  const commandSubstitution = writeSource(
    "command-substitution",
    lines("printf $(x)"),
  );
  const quotedLiteralDollar = writeSource(
    "quoted-literal-dollar",
    lines('printf "$"'),
  );
  const quotedCommandSubstitution = writeSource(
    "quoted-command-substitution",
    lines('printf "$(x)"'),
  );
  assertIncrementalEqualsFresh(
    literalDollar,
    bracedExpansion,
    "insert-braced-expansion-delimiters",
    { byte: 8, deleteBytes: 0, insert: "{x}" },
  );
  assertIncrementalEqualsFresh(
    bracedExpansion,
    literalDollar,
    "delete-braced-expansion-delimiters",
    { byte: 8, deleteBytes: 3, insert: "" },
  );
  assertIncrementalEqualsFresh(
    quotedLiteralDollar,
    quotedCommandSubstitution,
    "insert-command-substitution-delimiters",
    { byte: 9, deleteBytes: 0, insert: "(x)" },
  );
  assertIncrementalEqualsFresh(
    quotedCommandSubstitution,
    quotedLiteralDollar,
    "delete-command-substitution-delimiters",
    { byte: 9, deleteBytes: 3, insert: "" },
  );

  const arithmeticExpansion = writeSource(
    "arithmetic-expansion",
    lines("printf $((x))"),
  );
  assertIncrementalEqualsFresh(
    commandSubstitution,
    arithmeticExpansion,
    "promote-command-substitution-to-arithmetic-expansion",
    { byte: 9, deleteBytes: 0, insert: "(" },
    { byte: 11, deleteBytes: 0, insert: ")" },
  );
  assertIncrementalEqualsFresh(
    arithmeticExpansion,
    commandSubstitution,
    "demote-arithmetic-expansion-to-command-substitution",
    { byte: 9, deleteBytes: 1, insert: "" },
    { byte: 11, deleteBytes: 1, insert: "" },
  );

  const backquoteDelimiterInitial = writeSource(
    "backquote-delimiter-initial",
    lines("echo [inner]"),
  );
  const backquoteDelimiterFinal = writeSource(
    "backquote-delimiter-final",
    lines("echo `inner`"),
  );
  assertIncrementalEqualsFresh(
    backquoteDelimiterInitial,
    backquoteDelimiterFinal,
    "backquote-delimiter",
    { byte: 5, deleteBytes: 1, insert: "`" },
    { byte: 11, deleteBytes: 1, insert: "`" },
  );
});

test("sh: substitution newlines and continuations remain stable", () => {
  const hereSubstitutionInitial = writeSource(
    "here-substitution-initial",
    lines("cmd <<E $(x y)", "body", "E"),
  );
  const hereSubstitutionFinal = writeSource(
    "here-substitution-final",
    lines("cmd <<E $(x", "y)", "body", "E"),
  );
  const hereSubstitutionOutput = parseValidCst(hereSubstitutionFinal);
  assertCstRange(hereSubstitutionOutput, "2:0-3:0", "body: here_document_body");
  assertCstRange(hereSubstitutionOutput, "0:8-1:2", "command_substitution");
  assertIncrementalEqualsFresh(
    hereSubstitutionInitial,
    hereSubstitutionFinal,
    "split-substitution-before-here-document",
    { byte: 11, deleteBytes: 1, insert: "\n" },
  );
  const pipeInitial = writeSource(
    "continuation-pipe-initial",
    lines("first  |second"),
  );
  const pipeFinal = writeSource(
    "continuation-pipe-final",
    lines("first\\", "  |second"),
  );
  for (const output of assertIncrementalEqualsFresh(
    pipeInitial,
    pipeFinal,
    "insert-boundary-continuation-before-pipe",
    { byte: 5, deleteBytes: 0, insert: "\\\n" },
  )) {
    assertNotContains(output, "cmd_suffix");
    assertCstRange(output, "0:5-0:6", "line_continuation");
  }

  const eofInitial = writeSource("continuation-eof-initial", lines("first"));
  const eofFinal = writeSource("continuation-eof-final", "first\\\n");
  for (const output of assertIncrementalEqualsFresh(
    eofInitial,
    eofFinal,
    "insert-trailing-continuation-at-input-end",
    { byte: 5, deleteBytes: 0, insert: "\\" },
  )) {
    assertNotContains(output, "cmd_suffix");
    assert.equal(continuationManifest(output).length, 1);
  }

  const closerInitial = writeSource(
    "continuation-closer-initial",
    lines("x=$( a )"),
  );
  const closerFinal = writeSource(
    "continuation-closer-final",
    lines("x=$( a\\", ")"),
  );
  for (const output of assertIncrementalEqualsFresh(
    closerInitial,
    closerFinal,
    "replace-blank-with-continuation-before-closer",
    { byte: 6, deleteBytes: 1, insert: "\\\n" },
  )) {
    assertNotContains(output, "cmd_suffix");
    assert.equal(continuationManifest(output).length, 1);
  }

  const substitutionDepth = 24;
  let nestedSubstitutions = "'a'";
  for (let depth = 0; depth < substitutionDepth; depth += 1) {
    nestedSubstitutions = `$(${nestedSubstitutions} )`;
  }
  const nestedSubstitutionSource = writeSource(
    "nested-substitution-closers",
    `x=${nestedSubstitutions}\n`,
  );
  assertRepeatedColdParse(
    "valid",
    nestedSubstitutionSource,
    "nested-substitution-closers",
  );

  const arithmeticGroupDepth = 257;
  const deepArithmetic = writeSource(
    "deep-parenthesized-arithmetic",
    `echo $((${"(".repeat(arithmeticGroupDepth)}1${")".repeat(arithmeticGroupDepth)} + 1))\n`,
  );
  const deepArithmeticOutput = parseValidCst(deepArithmetic);
  assertContains(deepArithmeticOutput, "arithmetic_expansion");
  assertNotContains(deepArithmeticOutput, "command_substitution");
});

test("sh: embedded backquote case closers preserve enclosing arithmetic and patterns", () => {
  for (const [name, inner, depth] of [
    ["direct", "case y in esac", 1],
    ["nested", "case y in y) : \\`case z in esac\\`;; z) :;; esac", 2],
  ]) {
    for (const [context, prefix, suffix, node] of [
      ["arithmetic", ": $((1+$(", ")))\n", "arithmetic_expansion"],
      ["pattern", ": [$(", ")]\n", "pattern_bracket_source"],
    ]) {
      const command = `case x in x) : \`${inner}`;
      const tail = `\`;; z) :;; esac${suffix}`;
      const compactText = prefix + command + tail;
      const spacedText = `${prefix}${command} ${tail}`;
      const compact = writeSource(`${name}-${context}-compact`, compactText);
      const spaced = writeSource(`${name}-${context}-spaced`, spacedText);
      const offset = prefix.length + command.length;
      assertSameLogicalProjection(
        `${name}-${context}`,
        parseValidCst(spaced),
        parseValidCst(compact),
      );
      for (const [before, after, deleteBytes, insert] of [
        [spaced, compact, 1, ""],
        [compact, spaced, 0, " "],
      ]) {
        for (const output of assertIncrementalEqualsFresh(
          before,
          after,
          `${name}-${context}`,
          { byte: offset, deleteBytes, insert },
        )) {
          assertOccurrenceCount(output, node, 1);
          assertOccurrenceCount(output, "command_substitution_body", 1);
          assertOccurrenceCount(output, "backquote_substitution_body", depth);
          assertNotContains(output, "subshell");
        }
      }
    }
  }
});

test("sh: backquote closers delimit keywords and trailing word continuations", () => {
  const contexts = [
    { context: "nested", prefix: ": `: \\`", suffix: "\\``\n", depth: 2 },
    {
      context: "deeper",
      prefix: ": `: \\`: \\\\\\`",
      suffix: "\\\\\\`\\``\n",
      depth: 3,
    },
    { context: "quoted", prefix: ': "`: \\`', suffix: '\\``"\n', depth: 2 },
  ];
  const bodies = [
    {
      bodyName: "conditional",
      body: "if :; then :; fi",
      node: "if_clause",
      terminal: "fi_keyword",
      offset: 14,
      length: 2,
    },
    {
      bodyName: "loop",
      body: "while :; do :; done",
      node: "while_clause",
      terminal: "done_keyword",
      offset: 15,
      length: 4,
    },
    {
      bodyName: "case",
      body: "case x in x) :;; esac",
      node: "case_clause",
      terminal: "esac_keyword",
      offset: 17,
      length: 4,
    },
    {
      bodyName: "brace",
      body: "{ :; }",
      node: "brace_group",
      terminal: '"}"',
      offset: 5,
      length: 1,
    },
    {
      bodyName: "word",
      body: "x",
      node: "simple_command",
      terminal: "literal `x`",
      offset: 0,
      length: 1,
    },
  ];
  const layouts = [
    { layoutName: "adjacent", layout: "", continuationOffsets: [] },
    { layoutName: "continued", layout: "\\\n", continuationOffsets: [0] },
    { layoutName: "folded", layout: "\\\\\n", continuationOffsets: [1] },
    {
      layoutName: "spaced-folded",
      layout: " \\\\\n",
      continuationOffsets: [2],
    },
  ];
  for (const { context, prefix, suffix, depth } of contexts) {
    for (const { bodyName, body, node, terminal, offset, length } of bodies) {
      for (const { layoutName, layout, continuationOffsets } of layouts) {
        const name = `${context}-${bodyName}-${layoutName}`;
        const sourceText = prefix + body + layout + suffix;
        const source = writeSource(name, sourceText);
        const boundary = prefix.length + body.length;
        const spacedText = `${sourceText.slice(0, boundary)} ${sourceText.slice(boundary)}`;
        const spaced = writeSource(`${name}-spaced`, spacedText);
        for (const output of assertIncrementalEqualsFresh(
          spaced,
          source,
          name,
          { byte: boundary, deleteBytes: 1, insert: "" },
        )) {
          assertContains(output, node);
          assertOccurrenceCount(output, "backquote_substitution_body", depth);
          assertCstRange(
            output,
            `0:${prefix.length + offset}-0:${prefix.length + offset + length}`,
            terminal,
          );
        }
        assert.deepEqual(
          lineContinuationManifest(runQuery(source)),
          continuationOffsets.map(
            (column) => `0:${boundary + column}-0:${boundary + column + 1}`,
          ),
          name,
        );
      }
    }
  }
});

test("sh: runtime fragments can complete arithmetic lexemes and productions", () => {
  for (const { name, expression, completion, completed, lexemes = [] } of [
    {
      name: "hexadecimal-prefix",
      expression: `0x\${x}`,
      completion: "F",
      completed: "0xF",
      lexemes: [["0x", "arithmetic_source_fragment"]],
    },
    {
      name: "uppercase-hexadecimal-prefix",
      expression: `0X\${x}`,
      completion: "F",
      completed: "0XF",
      lexemes: [["0X", "arithmetic_source_fragment"]],
    },
    {
      name: "octal-suffix-completed-as-decimal",
      expression: `\${x}08`,
      completion: "1",
      completed: "108",
      lexemes: [["08", "arithmetic_source_fragment"]],
    },
    {
      name: "numeric-suffix-completed-as-name",
      expression: `\${x}123abc`,
      completion: "value",
      completed: "value123abc",
      lexemes: [["123abc", "arithmetic_source_fragment"]],
    },
    {
      name: "nonhexadecimal-suffix-completed-as-name",
      expression: `\${x}0xg`,
      completion: "value",
      completed: "value0xg",
      lexemes: [["0xg", "arithmetic_source_fragment"]],
    },
    {
      name: "parenthesized-hexadecimal-prefix",
      expression: `(0x\${x}) * 2`,
      completion: "F",
      completed: "(0xF) * 2",
      lexemes: [["0x", "arithmetic_source_fragment"]],
    },
    {
      name: "name-prefix",
      expression: `foo\${x}`,
      completion: "bar",
      completed: "foobar",
      lexemes: [["foo", "arithmetic_variable"]],
    },
    {
      name: "octal-prefix",
      expression: `0\${x}`,
      completion: "7",
      completed: "07",
    },
    {
      name: "empty-numeric-fragment",
      expression: `1\${x}2`,
      completion: "",
      completed: "12",
    },
    {
      name: "numeric-suffix-and-operator",
      expression: `1\${x} 2`,
      completion: "+",
      completed: "1+ 2",
    },
    {
      name: "equality-operator",
      expression: `1 =\${x} 2`,
      completion: "=",
      completed: "1 == 2",
    },
    {
      name: "conditional-prefix",
      expression: `\${x} : 2`,
      completion: "1 ? 3",
      completed: "1 ? 3 : 2",
    },
    {
      name: "conditional-suffix",
      expression: `1 ? \${x}`,
      completion: "2 : 3",
      completed: "1 ? 2 : 3",
    },
    {
      name: "assignment-target",
      expression: `\${x} = 1`,
      completion: "a",
      completed: "a = 1",
    },
    {
      name: "parenthesized-assignment-target",
      expression: `(\${x}) = 1`,
      completion: "a",
      completed: "(a) = 1",
    },
    {
      name: "conditional-assignment-consequence",
      expression: `a + \${x} = 2 : 3`,
      completion: "b ? c",
      completed: "a + b ? c = 2 : 3",
    },
    {
      name: "parenthesized-operand",
      expression: `(1 \${x}) * 2`,
      completion: "+ 3",
      completed: "(1 + 3) * 2",
    },
    {
      name: "operator-before-group",
      expression: `\${x}(1 + 2)`,
      completion: "2 * ",
      completed: "2 * (1 + 2)",
    },
  ]) {
    assert.equal(expression.replace(`\${x}`, completion), completed, name);
    for (const [variant, value] of [
      ["runtime", expression],
      ["completion", completed],
    ]) {
      const contents = `echo $((${value}))\n`;
      const output = parseValidCst(writeSource(`${name}-${variant}`, contents));
      assertOccurrenceCount(output, "arithmetic_expansion\n", 1);
      assertOccurrenceCount(output, "command_substitution\n", 0);
      assertCstRange(
        output,
        `0:5-0:${contents.length - 1}`,
        "arithmetic_expansion",
      );
      assertOccurrenceCount(
        output,
        "arithmetic_source_fragment",
        variant === "runtime"
          ? lexemes.filter(([, type]) => type === "arithmetic_source_fragment")
              .length
          : 0,
      );
      if (variant === "runtime") {
        for (const [spelling, type] of lexemes) {
          const start = contents.indexOf(spelling, 8);
          assertCstRange(
            output,
            `0:${start}-0:${start + spelling.length}`,
            type,
          );
        }
      }
    }
  }
});

test("sh: character-class source colons close only before a right bracket", () => {
  for (const [
    name,
    initial,
    final,
    byte,
    classRange,
    contentRange,
    content,
    closerRange,
  ] of [
    [
      "assignment-adjacent-colons",
      "x=[[:a:]]\n",
      "x=[[:a::]]\n",
      6,
      "0:3-0:9",
      "0:5-0:7",
      "a:",
      "0:7-0:8",
    ],
    [
      "word-interior-colon",
      "echo [[:ab:]]\n",
      "echo [[:a:b:]]\n",
      9,
      "0:6-0:13",
      "0:8-0:11",
      "a:b",
      "0:11-0:12",
    ],
    [
      "parameter-pattern-colon",
      `echo \${x#[[:a:]]}\n`,
      `echo \${x#[[:a::]]}\n`,
      13,
      "0:10-0:16",
      "0:12-0:14",
      "a:",
      "0:14-0:15",
    ],
    [
      "tilde-user-colon",
      "echo ~[[:a:]]\n",
      "echo ~[[:a::]]\n",
      10,
      "0:7-0:13",
      "0:9-0:11",
      "a:",
      "0:11-0:12",
    ],
    [
      "colon-before-expansion",
      "echo [[:a$x:]]\n",
      "echo [[:a:$x:]]\n",
      9,
      "0:6-0:14",
      "0:8-0:10",
      "a:",
      "0:12-0:13",
    ],
  ]) {
    for (const output of assertIncrementalEqualsFresh(
      writeSource(`${name}-initial`, initial),
      writeSource(`${name}-final`, final),
      name,
      { byte, deleteBytes: 0, insert: ":" },
    )) {
      assertCstDirectChildRange(
        output,
        classRange,
        "member: pattern_character_class_source",
        contentRange,
        `name: pattern_character_class_content_source \`${content}\``,
      );
      assertCstDirectChildRange(
        output,
        classRange,
        "member: pattern_character_class_source",
        closerRange,
        '":"',
      );
    }
  }
});

test("sh: bracket ranges consume source endpoints from left to right", () => {
  for (const { name, pattern, ranges } of [
    { name: "shared-endpoint", pattern: "[a-c-e]", ranges: [[1, 4]] },
    {
      name: "separate-ranges",
      pattern: "[a-c-e-g]",
      ranges: [
        [1, 4],
        [5, 8],
      ],
    },
    { name: "trailing-hyphens", pattern: "[a-b--]", ranges: [[1, 4]] },
    {
      name: "hyphen-start-after-range",
      pattern: "[a-b--c]",
      ranges: [
        [1, 4],
        [4, 7],
      ],
    },
    { name: "repeated-hyphens", pattern: "[-----]", ranges: [[1, 4]] },
    { name: "repeated-endpoints", pattern: "[a-a-a]", ranges: [[1, 4]] },
    { name: "trailing-hyphen", pattern: "[a-]", ranges: [] },
    { name: "class-after-hyphen", pattern: "[a-[:alpha:]]", ranges: [[1, 4]] },
    { name: "class-before-hyphen", pattern: "[[:alpha:]-z]", ranges: [] },
    { name: "equivalence-after-hyphen", pattern: "[a-[=x=]]", ranges: [] },
    { name: "collating-endpoint", pattern: "[a-[.ch.]-z]", ranges: [[1, 9]] },
    { name: "quoted-endpoints", pattern: "['a'-'c'-e]", ranges: [[1, 8]] },
    { name: "expanded-endpoint", pattern: `[a-\${x}-e]`, ranges: [[1, 7]] },
    { name: "initial-right-bracket", pattern: "[]-a-c]", ranges: [[1, 4]] },
    { name: "left-bracket-endpoint", pattern: "[a-[]", ranges: [[1, 4]] },
    { name: "escaped-right-bracket", pattern: "[a-\\]-e]", ranges: [[1, 5]] },
  ]) {
    for (const [context, prefix, suffix] of [
      ["word", "printf ", "\n"],
      ["assignment", "value=", "\n"],
      ["parameter", ': "${v#', '}"\n'],
      ["case", "case v in ", ") :;; esac\n"],
    ]) {
      const source = writeSource(
        `range-${name}-${context}`,
        prefix + pattern + suffix,
      );
      const output = parseValidCst(source);
      assertOccurrenceCount(output, "pattern_bracket_source", 1);
      assertOccurrenceCount(
        output,
        "pattern_bracket_range_source",
        ranges.length,
      );
      for (const [start, end] of ranges) {
        assertCstRange(
          output,
          `0:${prefix.length + start}-0:${prefix.length + end}`,
          "pattern_bracket_range_source",
        );
      }
    }
  }
});

test("sh: right-hand character class shapes and collating symbols own different bracket boundaries", () => {
  for (const [context, prefix, suffix] of [
    ["word", "printf ", "\n"],
    ["assignment", "value=", "\n"],
    ["parameter", ': "${v#', '}"\n'],
    ["case", "case v in ", ") :;; esac\n"],
  ]) {
    const initialText = `${prefix}[Xa-[:digit:]]${suffix}`;
    const finalText = `${prefix}[Xa-[.c.]]${suffix}`;
    const initial = writeSource(`${context}-class-range-end`, initialText);
    const final = writeSource(`${context}-collating-range-end`, finalText);
    const edit = {
      byte: prefix.length + 4,
      deleteBytes: 9,
      insert: "[.c.]",
    };
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `${context}-class-to-collating`,
      edit,
    )) {
      assertOccurrenceCount(output, "pattern_collating_symbol_source", 1);
      assertCstRange(
        output,
        `0:${prefix.length}-0:${prefix.length + 10}`,
        "pattern_bracket_source",
      );
    }
    for (const output of assertIncrementalEqualsFresh(
      final,
      initial,
      `${context}-collating-to-class`,
      { byte: prefix.length + 4, deleteBytes: 5, insert: "[:digit:]" },
    )) {
      assertOccurrenceCount(output, "pattern_character_class_source", 0);
      assertCstRange(
        output,
        `0:${prefix.length}-0:${prefix.length + 13}`,
        "pattern_bracket_source",
      );
      assertCstDirectChildRange(
        output,
        `0:${prefix.length + 2}-0:${prefix.length + 5}`,
        "member: pattern_bracket_range_source",
        `0:${prefix.length + 4}-0:${prefix.length + 5}`,
        "end: pattern_bracket_character_source `[`",
      );
      assertCstRange(
        output,
        `0:${prefix.length + 13}-0:${prefix.length + 14}`,
        "literal `]`",
      );
    }
  }
});

function lexicalTexts(output, source, type) {
  const bytes = Buffer.from(source);
  return sourceNodes(output, bytes)
    .filter((entry) => entry.type === type)
    .map(({ start, end }) =>
      bytes.subarray(start, end).toString().replaceAll("\\\n", ""),
    );
}

const fixtures = [
  {
    name: "ordinary punctuation stays in one literal run",
    source: ": foo/§bar:baz#x=~$§.\n",
    type: "literal",
    texts: [":", "foo/bar:baz#x=~$."],
    brackets: 0,
  },
  {
    name: "unclosed brackets stay in one literal run",
    source: ": [§[§prefix\n",
    type: "literal",
    texts: [":", "[[prefix"],
    brackets: 0,
  },
  {
    name: "failed outer class opener preserves its complete inner bracket",
    source: ": [§[:§invalid]§suffix\n",
    type: "literal",
    texts: [":", "[", "suffix"],
    brackets: 1,
  },
  {
    name: "nested failed class prefixes retain the final complete bracket",
    source: ": [[:§[§[:§]\n",
    type: "literal",
    texts: [":", "[[:["],
    brackets: 1,
  },
  {
    name: "deferred bracket literals resume after a wildcard",
    source: ": [§*§[§ab§c\n",
    type: "literal",
    texts: [":", "[", "[abc"],
    brackets: 0,
  },
  {
    name: "quoted incomplete prefixes retain repeated complete suffixes",
    source: ': [§a"x"§*§[.§][§a"x"§*§[.§]\n',
    type: "literal",
    texts: [":", "[a", "[a"],
    brackets: 2,
  },
  {
    name: "fallback scope resumes after a nested command source",
    source: ": [§a$( : [§b)§tail\n",
    type: "literal",
    texts: [":", "[a", ":", "[b", "tail"],
    brackets: 0,
  },
  {
    name: "parameter incomplete classes preserve the inner complete bracket",
    source: `: \${x#[§[:§$ §]}\n`,
    type: "literal",
    texts: [":", "["],
    brackets: 1,
  },
  {
    name: "tilde user boundaries precede apparent bracket closers",
    source: ": ~[§a§/b]\n",
    type: "literal",
    texts: [":", "[a", "/b]"],
    brackets: 0,
    tildes: 1,
  },
  {
    name: "assignment fallback keeps the tilde colon in one literal",
    source: "A=[§a§:§~/x]\n",
    type: "literal",
    texts: ["[a:", "/x]"],
    brackets: 0,
    tildes: 1,
  },
  {
    name: "assignment class prefixes yield to a following tilde",
    source: "A=[§[:§~/x:]]\n",
    type: "literal",
    texts: ["[[:", "/x:]]"],
    brackets: 0,
    tildes: 1,
  },
  {
    name: "bracket punctuation has individual character owners",
    source: ": [a§!§:§.§=§$§]\n",
    type: "pattern_bracket_character_source",
    texts: ["a", "!", ":", ".", "=", "$"],
    brackets: 1,
  },
  {
    name: "collating symbols join text across continuations",
    source: ": [§[§.c§h.§]§]\n",
    type: "pattern_collating_symbol_character_source",
    texts: ["ch"],
    brackets: 1,
  },
  {
    name: "an interior dot stays in the collating name",
    source: ": [[.a§.§b.]]\n",
    type: "pattern_collating_symbol_character_source",
    texts: ["a.b"],
    brackets: 1,
  },
  {
    name: "an interior equals sign stays in the equivalence name",
    source: ": [[=a§=§b=]]\n",
    type: "pattern_equivalence_class_character_source",
    texts: ["a=b"],
    brackets: 1,
  },
  {
    name: "equivalence classes retain delimiter ownership",
    source: ": [§[§=x§=§]§]\n",
    type: "pattern_equivalence_class_character_source",
    texts: ["x"],
    brackets: 1,
  },
  {
    name: "parameter brackets use the same character owners",
    source: `: \${v#[a§!§:§.§=§$§]}\n`,
    type: "pattern_bracket_character_source",
    texts: ["a", "!", ":", ".", "=", "$"],
    brackets: 1,
  },
  {
    name: "ordinary tilde after a quote remains literal",
    source: ': "x"§~roo§t\n',
    type: "literal",
    texts: [":", "~root"],
    brackets: 0,
    tildes: 0,
  },
  {
    name: "parameter tilde after a quote remains literal",
    source: `: \${v:-"x"§~roo§t}\n`,
    type: "literal",
    texts: [":", "~root"],
    brackets: 0,
    tildes: 0,
  },
];

for (const fixture of fixtures) {
  test(`pattern source: ${fixture.name}`, () => {
    let logicalOutput;
    for (const continuation of ["", "\\\n"]) {
      const source = fixture.source.replaceAll("§", continuation);
      const output = parseValidCst(writeSource(fixture.name, source));
      assert.deepEqual(
        lexicalTexts(output, source, fixture.type),
        fixture.texts,
      );
      assertNodeCount(output, "pattern_bracket_source", fixture.brackets);
      if (fixture.tildes !== undefined)
        assertNodeCount(output, "tilde_expansion", fixture.tildes);
      if (logicalOutput === undefined) logicalOutput = output;
      else assertSameLogicalProjection(fixture.name, logicalOutput, output);
    }
  });
}

test("backquote escape decoding resumes at the next bracket character", () => {
  for (const count of [1, 2, 3, 4]) {
    for (const suffix of ["]", "a]", "-a]"]) {
      const source = `: \`: [${"\\".repeat(count)}${suffix}\`\n`;
      const output = parseValidCst(
        writeSource(`bracket-escape-${count}-${suffix}`, source),
      );
      const escapedEnd = 6 + count + (count < 3 ? 1 : 0);
      assertCstRange(output, `0:6-0:${escapedEnd}`, "escaped_character");
      assertNodeCount(output, "escaped_character", 1);
      assertNodeCount(
        output,
        "pattern_bracket_source",
        suffix === "]" && count < 3 ? 0 : 1,
      );
      assertNodeCount(
        output,
        "pattern_bracket_range_source",
        suffix === "-a]" && count >= 3 ? 1 : 0,
      );
    }
  }
});

test("sh: arithmetic grouping, lvalues, and unary operators remain stable", () => {
  const backquoteBroken = writeSource(
    "arithmetic-backquote-broken",
    lines(": $((+x `+ y))"),
  );
  const backquoteRestored = writeSource(
    "arithmetic-backquote-restored",
    lines(": $((+x + y))"),
  );
  assertIncrementalEqualsFresh(
    backquoteBroken,
    backquoteRestored,
    "structured-reading-survives-backquote-undo",
    { byte: 8, deleteBytes: 1, insert: "" },
  );

  const parenthesizedInitial = writeSource(
    "arithmetic-parenthesized-initial",
    lines(': "$((a + b))"'),
  );
  const parenthesizedFinal = writeSource(
    "arithmetic-parenthesized-final",
    lines(': "$(((a + b)))"'),
  );
  assertIncrementalEqualsFresh(
    parenthesizedInitial,
    parenthesizedFinal,
    "parenthesize-arithmetic-expression",
    { byte: 6, deleteBytes: 5, insert: "(a + b)" },
  );
  assertIncrementalEqualsFresh(
    parenthesizedFinal,
    parenthesizedInitial,
    "unparenthesize-arithmetic-expression",
    { byte: 6, deleteBytes: 7, insert: "a + b" },
  );

  const lvalueInitial = writeSource(
    "arithmetic-lvalue-initial",
    lines(': "$((name = 1))"'),
  );
  const lvalueParenthesized = writeSource(
    "arithmetic-lvalue-parenthesized",
    lines(': "$(((name) = 1))"'),
  );
  const [, lvalueOutput] = assertIncrementalEqualsFresh(
    lvalueInitial,
    lvalueParenthesized,
    "parenthesize-arithmetic-assignment-lvalue",
    { byte: 6, deleteBytes: 0, insert: "(" },
    { byte: 11, deleteBytes: 0, insert: ")" },
  );
  assertIncrementalEqualsFresh(
    lvalueParenthesized,
    lvalueInitial,
    "unparenthesize-arithmetic-assignment-lvalue",
    { byte: 6, deleteBytes: 1, insert: "" },
    { byte: 10, deleteBytes: 1, insert: "" },
  );
  for (const [range, item] of [
    ["0:3-0:18", "arithmetic_expansion"],
    ["0:6-0:16", "expression: arithmetic_assignment_expression"],
    ["0:6-0:12", "left: parenthesized_arithmetic"],
    ["0:7-0:11", "expression: arithmetic_variable"],
    ["0:13-0:14", "operator: arithmetic_operator"],
    ["0:15-0:16", "right: arithmetic_number"],
  ]) {
    assertCstRange(lvalueOutput, range, item);
  }

  const nonLvalueInitial = writeSource(
    "arithmetic-non-lvalue-initial",
    lines(': "$(((name) = 2))"'),
  );
  const nonLvalueFinal = writeSource(
    "arithmetic-non-lvalue-final",
    lines(': "$(((name + 1) = 2))"'),
  );
  parseRecoveryAfterEdits(
    nonLvalueInitial,
    nonLvalueFinal,
    "make-parenthesized-arithmetic-non-lvalue",
    { byte: 11, deleteBytes: 0, insert: " + 1" },
  );
  assertIncrementalEqualsFresh(
    nonLvalueFinal,
    nonLvalueInitial,
    "restore-parenthesized-arithmetic-lvalue",
    { byte: 11, deleteBytes: 4, insert: "" },
  );

  const openingLayoutInitial = writeSource(
    "arithmetic-opening-layout-initial",
    lines(': "$((a+1))"'),
  );
  const openingLayoutFinal = writeSource(
    "arithmetic-opening-layout-final",
    lines(': "$(( a+1))"'),
  );
  assertIncrementalEqualsFresh(
    openingLayoutInitial,
    openingLayoutFinal,
    "insert-arithmetic-opening-layout",
    { byte: 6, deleteBytes: 0, insert: " " },
  );
  assertIncrementalEqualsFresh(
    openingLayoutFinal,
    openingLayoutInitial,
    "delete-arithmetic-opening-layout",
    { byte: 6, deleteBytes: 1, insert: "" },
  );

  const negationInitial = writeSource(
    "arithmetic-negation-initial",
    lines(': "$((!a))"'),
  );
  const negationFinal = writeSource(
    "arithmetic-negation-final",
    lines(': "$((! a))"'),
  );
  assertIncrementalEqualsFresh(
    negationInitial,
    negationFinal,
    "insert-arithmetic-negation-layout",
    { byte: 7, deleteBytes: 0, insert: " " },
  );
  assertIncrementalEqualsFresh(
    negationFinal,
    negationInitial,
    "delete-arithmetic-negation-layout",
    { byte: 7, deleteBytes: 1, insert: "" },
  );

  for (const [
    name,
    initialText,
    finalText,
    offset,
    expressionRange,
    operandRange,
  ] of [
    ["bang", "x=$((!-a))", "x=$((! -a))", 6, "0:5-0:9", "0:7-0:9"],
    ["plus", ": $((+-a))", ": $((+ -a))", 6, "0:5-0:9", "0:7-0:9"],
    ["minus", ": $((-+a))", ": $((- +a))", 6, "0:5-0:9", "0:7-0:9"],
    [
      "separated-sign",
      ': "$((+ +a))"',
      ': "$((+  +a))"',
      7,
      "0:6-0:11",
      "0:9-0:11",
    ],
  ]) {
    const initial = writeSource(
      `arithmetic-unary-${name}-initial`,
      lines(initialText),
    );
    const final = writeSource(
      `arithmetic-unary-${name}-final`,
      lines(finalText),
    );
    const [, output] = assertIncrementalEqualsFresh(
      initial,
      final,
      `insert-arithmetic-unary-${name}-blank`,
      { byte: offset, deleteBytes: 0, insert: " " },
    );
    assertCstRange(
      output,
      expressionRange,
      "expression: arithmetic_unary_expression",
    );
    assertCstRange(
      output,
      operandRange,
      "operand: arithmetic_unary_expression",
    );
    assertOccurrenceCount(output, "arithmetic_unary_expression", 2);
    assertNotContains(output, "command_substitution");
    assertIncrementalEqualsFresh(
      final,
      initial,
      `delete-arithmetic-unary-${name}-blank`,
      { byte: offset, deleteBytes: 1, insert: "" },
    );
  }

  const backquoteInitial = writeSource(
    "backquote-continuation-initial",
    lines("echo `printf body`"),
  );
  const backquoteFinal = writeSource(
    "backquote-continuation-final",
    lines("echo `\\", "printf body`"),
  );
  const backquoteOutput = parseValidCst(backquoteFinal);
  const backquoteToken = '"\\`"';
  assertCstRange(backquoteOutput, "0:5-0:6", backquoteToken);
  assertCstRange(backquoteOutput, "0:6-0:7", "line_continuation");
  assertCstRange(backquoteOutput, "1:11-1:12", backquoteToken);
  assertNotContains(backquoteOutput, "ERROR");
  assertIncrementalEqualsFresh(
    backquoteInitial,
    backquoteFinal,
    "insert-backquote-body-continuation",
    { byte: 6, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    backquoteFinal,
    backquoteInitial,
    "delete-backquote-body-continuation",
    { byte: 6, deleteBytes: 2, insert: "" },
  );

  for (const [name, initial, final, edit] of [
    [
      "operand",
      "x=$((1 +",
      "x=$((1 + 2))\n",
      { byte: 8, deleteBytes: 0, insert: " 2))\n" },
    ],
    [
      "parameter",
      "x=$((1 + $",
      "x=$((1 + $x))\n",
      { byte: 10, deleteBytes: 0, insert: "x))\n" },
    ],
  ]) {
    const incomplete = writeSource(`arithmetic-incomplete-${name}`, initial);
    assertNotContains(
      parseRecovery(incomplete, `input ending before an arithmetic ${name}`),
      "command_substitution",
    );
    const completed = writeSource(`arithmetic-completed-${name}`, final);
    for (const output of assertIncrementalEqualsFresh(
      incomplete,
      completed,
      `complete-arithmetic-${name}-after-recovery`,
      edit,
    )) {
      assertContains(output, "arithmetic_expansion");
    }
  }
});

test("sh: dynamic parameter words keep tilde literal across separator edits", () => {
  const initial = writeSource("parameter-tilde-slash", `echo \${x:-~$u/b}\n`);
  for (const [name, separator, end] of [
    ["space", " ", "0:15"],
    ["newline", "\n", "1:1"],
  ]) {
    const final = writeSource(
      `parameter-tilde-${name}`,
      `echo \${x:-~$u${separator}b}\n`,
    );
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `replace-tilde-slash-with-${name}`,
      { byte: 13, deleteBytes: 1, insert: separator },
    )) {
      assertNodeCount(output, "tilde_expansion", 0);
      assertCstRange(output, `0:10-${end}`, "word: parameter_word");
      assertCstRange(output, "0:11-0:13", "parameter_expansion");
    }
    for (const output of assertIncrementalEqualsFresh(
      final,
      initial,
      `replace-tilde-${name}-with-slash`,
      { byte: 13, deleteBytes: 1, insert: "/" },
    )) {
      assertNodeCount(output, "tilde_expansion", 0);
      assertCstRange(output, "0:10-0:15", "word: parameter_word");
      assertCstRange(output, "0:11-0:13", "parameter_expansion");
    }
  }
});

test("sh: backquote tails follow double-quote and parameter operand escape rules", () => {
  for (const [
    name,
    initialText,
    finalText,
    offset,
    range,
    finalNode,
    finalEscapeCount,
  ] of [
    [
      "ordinary",
      ': `: "\\a"`\n',
      ': `: "\\}"`\n',
      7,
      "0:6-0:8",
      "double_quote_text",
      0,
    ],
    [
      "parameter",
      ': `: "$' + '{x:-\\a}"`\n',
      ': `: "$' + '{x:-\\}}"`\n',
      12,
      "0:11-0:13",
      "double_quote_escape",
      1,
    ],
  ]) {
    const initial = writeSource(`${name}-ordinary-quoted-tail`, initialText);
    const final = writeSource(`${name}-closing-brace-tail`, finalText);
    const initialOutput = parseValidCst(initial);
    assertCstRange(initialOutput, range, "double_quote_text");
    assertNotContains(initialOutput, "double_quote_escape");
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `${name}-replace-tail-with-brace`,
      { byte: offset, deleteBytes: 1, insert: "}" },
    )) {
      assertCstRange(output, range, finalNode);
      assertOccurrenceCount(output, "double_quote_escape", finalEscapeCount);
    }
    assertIncrementalEqualsFresh(
      final,
      initial,
      `${name}-restore-ordinary-tail`,
      { byte: offset, deleteBytes: 1, insert: "a" },
    );
  }
});

test("sh: arithmetic lookahead folds surrounding backquote escapes", () => {
  const cases = [
    {
      name: "parameter-prefix",
      initial: ": `: $((x))`",
      final: ": `: $((\\$x))`",
      edit: { byte: 8, deleteBytes: 0, insert: "\\$" },
      reverse: { byte: 8, deleteBytes: 2, insert: "" },
      arithmetic: 1,
      commands: 0,
      ranges: [
        ["0:5-0:13", "arithmetic_expansion"],
        ["0:8-0:11", "expression: parameter_expansion"],
      ],
    },
    {
      name: "nested-arithmetic-parameter-prefix",
      initial: ": `: $(( $((x)) ))`",
      final: ": `: $(( $((\\$x)) ))`",
      edit: { byte: 12, deleteBytes: 0, insert: "\\$" },
      reverse: { byte: 12, deleteBytes: 2, insert: "" },
      arithmetic: 2,
      commands: 0,
      ranges: [
        ["0:5-0:20", "arithmetic_expansion"],
        ["0:9-0:17", "expression: arithmetic_expansion"],
        ["0:12-0:15", "expression: parameter_expansion"],
      ],
    },
    {
      name: "command-quoted-parenthesis",
      initial: ': "`: $(( $(printf 1; : \\"a\\") ))`"',
      final: ': "`: $(( $(printf 1; : \\")\\") ))`"',
      edit: { byte: 26, deleteBytes: 1, insert: ")" },
      reverse: { byte: 26, deleteBytes: 1, insert: "a" },
      arithmetic: 1,
      commands: 1,
      ranges: [
        ["0:6-0:33", "arithmetic_expansion"],
        ["0:10-0:30", "expression: command_substitution"],
        ["0:24-0:29", "double_quoted"],
      ],
    },
    {
      name: "parameter-quoted-brace",
      initial: ': "`: $(( $' + '{x:-\\"a\\"} ))`"',
      final: ': "`: $(( $' + '{x:-\\"}\\"} ))`"',
      edit: { byte: 17, deleteBytes: 1, insert: "}" },
      reverse: { byte: 17, deleteBytes: 1, insert: "a" },
      arithmetic: 1,
      commands: 0,
      ranges: [
        ["0:6-0:24", "arithmetic_expansion"],
        ["0:10-0:21", "expression: parameter_expansion"],
        ["0:15-0:20", "double_quoted"],
      ],
    },
    {
      name: "surviving-parameter-escape",
      initial: ": `: $((\\$x))`",
      final: ": `: $((\\\\$x))`",
      edit: { byte: 8, deleteBytes: 0, insert: "\\" },
      reverse: { byte: 8, deleteBytes: 1, insert: "" },
      arithmetic: 0,
      commands: 1,
      ranges: [["0:5-0:14", "command_substitution"]],
    },
  ];
  for (const entry of cases) {
    const initial = writeSource(
      `arithmetic-backquote-${entry.name}-initial`,
      lines(entry.initial),
    );
    const final = writeSource(
      `arithmetic-backquote-${entry.name}-final`,
      lines(entry.final),
    );
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `change-arithmetic-backquote-${entry.name}`,
      entry.edit,
    )) {
      assertOccurrenceCount(output, "arithmetic_expansion\n", entry.arithmetic);
      assertOccurrenceCount(output, "command_substitution\n", entry.commands);
      for (const [range, node] of entry.ranges) {
        assertCstRange(output, range, node);
      }
    }
    assertIncrementalEqualsFresh(
      final,
      initial,
      `restore-arithmetic-backquote-${entry.name}`,
      entry.reverse,
    );
  }
});
