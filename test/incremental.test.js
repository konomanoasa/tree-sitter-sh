import assert from "node:assert/strict";
import { test } from "node:test";
import {
  assertContains,
  assertCstDirectChildRange,
  assertCstRange,
  assertNodeCount,
  assertNotContains,
  assertOccurrenceCount,
  assertSameLogicalProjection,
  cstFingerprint,
  hasRecovery,
} from "./support/cst.js";
import {
  applyEdits,
  assertIncrementalEqualsFresh,
  compareIncrementalAndFresh,
  lines,
  parseRecoveryAfterEdits,
  parseValidCst,
  runParse,
  writeSource,
} from "./support/parser.js";
import { editingWorkloads } from "./support/workloads.js";

for (const { name, source, edit } of [
  {
    name: "a hex argument loses its final digit",
    source: ": $'\\x41Z'\n",
    edit: { byte: 7, deleteBytes: 1, insert: "" },
  },
  {
    name: "a comment loses its body",
    source: "#abc\n",
    edit: { byte: 1, deleteBytes: 3, insert: "" },
  },
  {
    name: "Unicode content changes rows and byte columns",
    source: "printf '終😀'\necho after\n",
    edit: { byte: 8, deleteBytes: 7, insert: "é\n行" },
  },
  {
    name: "zero parameter becomes positional",
    source: `echo \${00}\n`,
    edit: { byte: 8, deleteBytes: 1, insert: "1" },
  },
  {
    name: "zero parameter gains a continuation",
    source: `echo \${00}\n`,
    edit: { byte: 8, deleteBytes: 0, insert: "\\\n" },
  },
  {
    name: "EOF backslash gains an escaped character",
    source: "echo abc\\",
    edit: { byte: 9, deleteBytes: 0, insert: "x" },
  },
  {
    name: "EOF backslash becomes a line continuation",
    source: "echo abc\\",
    edit: { byte: 9, deleteBytes: 0, insert: "\nnext\n" },
  },
  {
    name: "EOF backslash after a continuation gains an escaped character",
    source: "echo \\\n\\",
    edit: { byte: 8, deleteBytes: 0, insert: "x" },
  },
  {
    name: "a newline after a case clause whose last item has ten commands in its pattern and no terminator",
    source:
      "case x in a) b;; $(c0; c1; c2; c3; c4; c5; c6; c7; c8; c9)) d\nesac\n",
    edit: { byte: 67, deleteBytes: 0, insert: "\n" },
  },
  {
    name: "a case item before an only item that has ten commands in its pattern and no terminator",
    source: "case x in\n$(c0; c1; c2; c3; c4; c5; c6; c7; c8; c9)) d\nesac\n",
    edit: { byte: 10, deleteBytes: 0, insert: "a) b;;\n" },
  },
  {
    name: "a command name before a semicolon whose here-document has ten commands in its body and ends a brace group",
    source: "{\ncat <<E;\n$(c0; c1; c2; c3; c4; c5; c6; c7; c8; c9)\nE\n}\n",
    edit: { byte: 2, deleteBytes: 3, insert: "tac" },
  },
  {
    name: "a command after an ampersand whose here-document has ten commands in its body",
    source:
      "(\ncat <<E &\n$(c0; c1; c2; c3; c4; c5; c6; c7; c8; c9)\nE\nwait\n)\n",
    edit: { byte: 56, deleteBytes: 5, insert: "" },
  },
]) {
  test(`sh: ${name} matches fresh parsing in both directions`, () => {
    const initial = writeSource(name, source);
    const final = writeSource(`${name}-edited`, applyEdits(source, [edit]));
    const reverse = {
      byte: edit.byte,
      deleteBytes: Buffer.byteLength(edit.insert),
      insert: Buffer.from(source)
        .subarray(edit.byte, edit.byte + edit.deleteBytes)
        .toString(),
    };
    compareIncrementalAndFresh({}, initial, final, name, edit);
    compareIncrementalAndFresh({}, final, initial, `${name}: reverse`, reverse);
    compareIncrementalAndFresh(
      {},
      initial,
      initial,
      `${name}: round trip`,
      edit,
      reverse,
    );
  });
}

const nestedDocuments =
  "<<ZZQ\n$(<<E\nE\nuntil(z);do>f;x&(<<'E'\nE\nf ) done)\nZZQ\n";

for (const { name, source: contents, byte } of [
  { name: "at EOF", source: nestedDocuments, byte: 5 },
  {
    name: "before trailing layout",
    source: `${nestedDocuments} \t# trailing\n\n`,
    byte: 5,
  },
  {
    name: "before another command",
    source: `${nestedDocuments}echo after\n`,
    byte: 5,
  },
  { name: "in a subshell", source: `(\n${nestedDocuments})\n`, byte: 7 },
  { name: "in a function", source: `f() {\n${nestedDocuments}}\n`, byte: 11 },
  {
    name: "in a command substitution",
    source: `echo "$(\n${nestedDocuments})"\n`,
    byte: 14,
  },
  {
    name: "in a backquote substitution",
    source: `echo \`\n${nestedDocuments}\`\n`,
    byte: 12,
  },
  {
    name: "in another here-document",
    source: `cat <<OUT\n$(\n${nestedDocuments})\nOUT\n`,
    byte: 18,
  },
  {
    name: "with a quoted body",
    source: "cat <<'OUT'\n$(if :; then printf x; fi)\nOUT\n",
    byte: 11,
  },
  {
    name: "with leading tabs removed",
    source: "cat <<-OUT\n\t$(printf x)\n\tOUT\n",
    byte: 10,
  },
  {
    name: "with queued quoted and unquoted bodies",
    source: "cat <<'A' <<B\n$(printf first)\nA\n$(printf second)\nB\n",
    byte: 13,
  },
  { name: "with an empty body", source: "cat <<OUT\nOUT\n", byte: 9 },
]) {
  test(`sh: here-document layout ${name} matches fresh parsing after terminator edits`, () => {
    const insertion = { byte, deleteBytes: 0, insert: ";" };
    const deletion = { byte, deleteBytes: 1, insert: "" };
    const initial = writeSource("here-document-layout-initial", contents);
    const edited = writeSource(
      "here-document-layout-edited",
      applyEdits(contents, [insertion]),
    );
    for (const { phase, from, to, edits } of [
      { phase: "insert", from: initial, to: edited, edits: [insertion] },
      { phase: "remove", from: edited, to: initial, edits: [deletion] },
      {
        phase: "round trip",
        from: initial,
        to: initial,
        edits: [insertion, deletion],
      },
    ]) {
      compareIncrementalAndFresh({}, from, to, `${name}: ${phase}`, ...edits);
    }
  });
}

test("sh: appending and removing a command preserves here-document layout ownership", () => {
  const insertion = {
    byte: nestedDocuments.length,
    deleteBytes: 0,
    insert: "echo after\n",
  };
  const deletion = {
    byte: nestedDocuments.length,
    deleteBytes: insertion.insert.length,
    insert: "",
  };
  const initial = writeSource("trailing-here-document", nestedDocuments);
  const edited = writeSource(
    "separator-here-document",
    applyEdits(nestedDocuments, [insertion]),
  );
  for (const { phase, from, to, edits } of [
    { phase: "append", from: initial, to: edited, edits: [insertion] },
    { phase: "remove", from: edited, to: initial, edits: [deletion] },
    {
      phase: "round trip",
      from: initial,
      to: initial,
      edits: [insertion, deletion],
    },
  ]) {
    compareIncrementalAndFresh({}, from, to, phase, ...edits);
  }
});

test("sh: fixed-seed edit histories restore fresh CSTs after repairs", () => {
  const seed = 1n;
  const historiesPerInput = 2;
  const forwardEditCount = 2;
  const maximumDeletionBytes = 2;
  const randomStateBits = 64;
  const randomMultiplier = 6_364_136_223_846_793_005n;
  const randomOutputShift = 32n;
  const inputs = [
    `echo x\\\nvalue "\${v:-$(printf x)}"\n`,
    `echo $((1 + \${v:-2}))\n`,
    "echo `echo \\`echo inner\\``\n",
    "cat <<OUT\n$(cat <<'IN'\nbody\nIN\n)\nOUT\n",
    "case x in [a-z]) printf '%s' \"$x\";; esac\n",
    "f() { if :; then echo ok; fi; } >output\n",
  ];
  const insertions = ["x", " ", "\n", "\\", "'", '"', "$", "(", ")", "}"];
  let random = seed;
  function next(maximum) {
    random = BigInt.asUintN(randomStateBits, random * randomMultiplier + 1n);
    return Number(random >> randomOutputShift) % maximum;
  }
  for (const [index, contents] of inputs.entries()) {
    const initial = writeSource("generated-initial", contents);
    for (let history = 0; history < historiesPerInput; history++) {
      let source = Buffer.from(contents);
      const edits = [];
      const reversals = [];
      for (let step = 0; step < forwardEditCount * 2; step++) {
        let edit;
        if (step < forwardEditCount) {
          const byte = next(source.length + 1);
          const deleteBytes = Math.min(
            next(maximumDeletionBytes + 1),
            source.length - byte,
          );
          const insert = insertions[next(insertions.length)];
          edit = { byte, deleteBytes, insert };
          reversals.push({
            byte,
            deleteBytes: Buffer.byteLength(insert),
            insert: source.subarray(byte, byte + deleteBytes).toString(),
          });
        } else {
          edit = reversals.pop();
        }
        edits.push(edit);
        source = applyEdits(source, [edit]);
        const final = writeSource("generated-final", source);
        const label = `seed ${seed}, input ${index}, history ${history}, step ${step}`;
        const results = compareIncrementalAndFresh(
          { mode: "recovery" },
          initial,
          final,
          label,
          ...edits,
        );
        if (step === forwardEditCount * 2 - 1) {
          for (const result of results) {
            assert.equal(result.status, 0, label);
            assert.equal(result.recovery, false, label);
          }
        }
      }
      assert.deepEqual(source, Buffer.from(contents));
    }
  }
});

for (const {
  name,
  source: contents,
  edit,
  recovery,
  reuse,
  counts = [],
} of editingWorkloads()) {
  test(`sh: ${name} preserves structure after editing`, () => {
    const source = writeSource(`${name}-initial`, contents);
    const final = writeSource(
      `${name}-edited`,
      applyEdits(Buffer.from(contents), [edit]),
    );
    if (recovery) {
      parseRecoveryAfterEdits(source, final, name, edit);
      return;
    }
    const results = compareIncrementalAndFresh(
      { debug: reuse },
      source,
      final,
      name,
      edit,
    );
    if (reuse)
      assert.match(
        results[0].debugOutput,
        /^reuse_node symbol:complete_command/m,
        name,
      );
    for (const result of results) {
      for (const [node, count] of counts)
        assertOccurrenceCount(result.output, node, count);
    }
  });
}

test("sh: every byte inside a Unicode payload can be deleted and repaired through an edit history", () => {
  const prefix = "printf '";
  const suffix = "' after\n";
  const payload = "é😀";
  const source = prefix + payload + suffix;
  const changed = `${prefix}x${suffix}`;
  const payloadByte = Buffer.byteLength(prefix);
  const payloadBytes = Buffer.byteLength(payload);
  const initial = writeSource("utf8-history-initial", source);
  const brokenPayloads = [
    [0xa9, 0xf0, 0x9f, 0x98, 0x80],
    [0xc3, 0xf0, 0x9f, 0x98, 0x80],
    [0xc3, 0xa9, 0x9f, 0x98, 0x80],
    [0xc3, 0xa9, 0xf0, 0x98, 0x80],
    [0xc3, 0xa9, 0xf0, 0x9f, 0x80],
    [0xc3, 0xa9, 0xf0, 0x9f, 0x98],
  ];
  for (const [removedByte, brokenPayload] of brokenPayloads.entries()) {
    const edits = [
      { byte: payloadByte + removedByte, deleteBytes: 1, insert: "" },
      { byte: payloadByte, deleteBytes: payloadBytes - 1, insert: payload },
      { byte: payloadByte, deleteBytes: payloadBytes, insert: "x" },
      { byte: payloadByte, deleteBytes: 1, insert: payload },
    ];
    const expected = [
      Buffer.concat([
        Buffer.from(prefix),
        Buffer.from(brokenPayload),
        Buffer.from(suffix),
      ]),
      Buffer.from(source),
      Buffer.from(changed),
      Buffer.from(source),
    ];
    for (const [step, expectedSource] of expected.entries()) {
      const history = edits.slice(0, step + 1);
      const label = `UTF-8 byte ${removedByte}, edit ${step + 1}`;
      assert.deepEqual(applyEdits(source, history), expectedSource, label);
      const final = writeSource("utf8-history-expected", expectedSource);
      const fresh = runParse({
        source: final,
        mode: "recovery",
        description: label,
      });
      const incremental = runParse({
        source: initial,
        expectedSource: final,
        edits: history,
        mode: "recovery",
        description: label,
      });
      if (step === 0) continue;
      for (const result of [fresh, incremental]) {
        assert.equal(result.status, 0, label);
        assert.equal(hasRecovery(result.output), false, label);
        const contents = step === 2 ? "x" : payload;
        const end = payloadByte + Buffer.byteLength(contents);
        assertCstDirectChildRange(
          result.output,
          `0:${payloadByte - 1}-0:${end + 1}`,
          "single_quoted",
          `0:${payloadByte}-0:${end}`,
          `single_quote_content \`${contents}\``,
        );
      }
      assert.equal(
        cstFingerprint(incremental.output),
        cstFingerprint(fresh.output),
        label,
      );
    }
  }
});

test("sh: nested backquotes preserve arithmetic classification across edits", () => {
  for (const [name, initialBody, finalBody, initialKind, finalKind] of [
    [
      "operator-to-subshell",
      ": $((1 `printf +` 2))",
      ": $((1 `printf +` 2; :))",
      "arithmetic_dynamic_expression",
      "subshell",
    ],
    [
      "assignment-target-to-operand",
      ": $((`printf a` = 1))",
      ": $((`printf a` + 1))",
      "arithmetic_dynamic_expression",
      "arithmetic_binary_expression",
    ],
  ]) {
    for (const depth of [1, 2]) {
      for (const quoted of [false, true]) {
        const wrap = (body) => {
          for (let level = 0; level < depth; level += 1) {
            body = `: \`${body.replaceAll("\\", "\\\\").replaceAll("`", "\\`")}\``;
          }
          return `${quoted ? `: "${body.slice(2)}"` : body}\n`;
        };
        const initialText = wrap(initialBody);
        const finalText = wrap(finalBody);
        const initial = writeSource(`${name}-initial`, initialText);
        const final = writeSource(`${name}-final`, finalText);
        let start = 0;
        while (initialText[start] === finalText[start]) start += 1;
        let suffix = 0;
        while (initialText.at(-suffix - 1) === finalText.at(-suffix - 1)) {
          suffix += 1;
        }
        for (const [before, after, beforeText, afterText, kind] of [
          [initial, final, initialText, finalText, finalKind],
          [final, initial, finalText, initialText, initialKind],
        ]) {
          for (const output of assertIncrementalEqualsFresh(
            before,
            after,
            `${name}-${depth}-${quoted}`,
            {
              byte: start,
              deleteBytes: beforeText.length - suffix - start,
              insert: afterText.slice(start, afterText.length - suffix),
            },
          )) {
            assertOccurrenceCount(output, `${kind}\n`, 1);
            assertOccurrenceCount(
              output,
              "arithmetic_expansion\n",
              kind === "subshell" ? 0 : 1,
            );
            assertOccurrenceCount(
              output,
              "command_substitution\n",
              kind === "subshell" ? 1 : 0,
            );
            assertOccurrenceCount(
              output,
              "backquote_substitution_body",
              depth + 1,
            );
          }
        }
      }
    }
  }
});

test("sh: numeric quote escapes keep their digit limits across edits", () => {
  for (const {
    name,
    initialText,
    finalText,
    edit,
    initialRange,
    finalRange,
    initialTail,
    finalTail,
  } of [
    {
      name: "third-hexadecimal-digit",
      initialText: ": $'\\x12g'\n",
      finalText: ": $'\\x123g'\n",
      edit: { byte: 8, deleteBytes: 0, insert: "3" },
      initialRange: "0:4-0:8",
      finalRange: "0:4-0:8",
      initialTail: "g",
      finalTail: "3g",
    },
    {
      name: "fourth-hexadecimal-digit",
      initialText: ": $'\\x123g'\n",
      finalText: ": $'\\x1234g'\n",
      edit: { byte: 9, deleteBytes: 0, insert: "4" },
      initialRange: "0:4-0:8",
      finalRange: "0:4-0:8",
      initialTail: "3g",
      finalTail: "34g",
    },
    {
      name: "backquote-third-hexadecimal-digit",
      initialText: ": `: $'\\\\x12g'`\n",
      finalText: ": `: $'\\\\x123g'`\n",
      edit: { byte: 12, deleteBytes: 0, insert: "3" },
      initialRange: "0:7-0:12",
      finalRange: "0:7-0:12",
      initialTail: "g",
      finalTail: "3g",
    },
    {
      name: "fifth-unicode-digit",
      initialText: ": $'\\u0041g'\n",
      finalText: ": $'\\u00412g'\n",
      edit: { byte: 10, deleteBytes: 0, insert: "2" },
      initialRange: "0:4-0:10",
      finalRange: "0:4-0:10",
      initialTail: "g",
      finalTail: "2g",
    },
    {
      name: "ninth-unicode-digit",
      initialText: ": $'\\U0001f600g'\n",
      finalText: ": $'\\U0001f6001g'\n",
      edit: { byte: 14, deleteBytes: 0, insert: "1" },
      initialRange: "0:4-0:14",
      finalRange: "0:4-0:14",
      initialTail: "g",
      finalTail: "1g",
    },
  ]) {
    const initial = writeSource(`${name}-initial`, initialText);
    const final = writeSource(`${name}-final`, finalText);
    for (const { before, after, change, range, tail } of [
      {
        before: initial,
        after: final,
        change: edit,
        range: finalRange,
        tail: finalTail,
      },
      {
        before: final,
        after: initial,
        change: { byte: edit.byte, deleteBytes: 1, insert: "" },
        range: initialRange,
        tail: initialTail,
      },
    ]) {
      for (const output of assertIncrementalEqualsFresh(
        before,
        after,
        name,
        change,
      )) {
        assertOccurrenceCount(output, "dollar_single_quote_escape", 1);
        assertCstRange(output, range, "dollar_single_quote_escape");
        const end = Number(range.split("-")[1].split(":")[1]);
        assertCstRange(
          output,
          `0:${end}-0:${end + tail.length}`,
          `dollar_single_quote_text \`${tail}\``,
        );
        assertCstRange(
          output,
          `0:${end + tail.length}-0:${end + tail.length + 1}`,
          JSON.stringify("'"),
        );
      }
    }
  }
});

test("sh: tilde prefixes retain ownership across bracket and backquote edits", () => {
  for (const { name, contents, prefixes } of [
    { name: "complete bracket", contents: "A=[a:~/x]\n", prefixes: ["~"] },
    { name: "incomplete bracket", contents: "A=[a:~/x\n", prefixes: ["~"] },
    { name: "nested bracket", contents: "A=[a[b:~/x]]\n", prefixes: ["~"] },
    {
      name: "closing bracket in login name",
      contents: "A=[a:~root]/x\n",
      prefixes: ["~root]"],
    },
    {
      name: "character class",
      contents: "A=[[:alpha:]:~/x]\n",
      prefixes: ["~"],
    },
    { name: "class marker colon", contents: "A=[[:~/x]]\n", prefixes: ["~"] },
    { name: "collating symbol", contents: "A=[[.a:~/x.]]\n", prefixes: ["~"] },
    { name: "equivalence class", contents: "A=[[=a:~/x=]]\n", prefixes: ["~"] },
    { name: "two prefixes", contents: "A=[a:~/x]:~/y\n", prefixes: ["~", "~"] },
    {
      name: "parameter after colon",
      contents: `A=[a:\${x}:~/x]\n`,
      prefixes: ["~"],
    },
    {
      name: "command after colon",
      contents: "A=[a:$(printf x):~/x]\n",
      prefixes: ["~"],
    },
    {
      name: "backquote after colon",
      contents: "A=[a:`printf x`:~/x]\n",
      prefixes: ["~"],
    },
    {
      name: "nested backquote",
      contents: ": `: \\`A=[a:~x\\``\n",
      prefixes: ["~x"],
    },
    {
      name: "nested backquote assignment",
      contents: ": `: \\`A=~x\\``\n",
      prefixes: ["~x"],
    },
    {
      name: "nested backquote argument",
      contents: ": `: \\`: ~x\\``\n",
      prefixes: ["~x"],
    },
    { name: "escaped colon", contents: "A=[a\\:~/x]\n", prefixes: [] },
    { name: "quoted colon", contents: 'A=[a":"~/x]\n', prefixes: [] },
    { name: "nested colon", contents: `A=[a\${x:-:}~/x]\n`, prefixes: [] },
    { name: "quoted tilde", contents: 'A=[a:"~"/x]\n', prefixes: [] },
    { name: "ordinary word", contents: ": [a:~/x]\n", prefixes: [] },
    { name: "parameter word", contents: `: \${x:-[a:~/x]}\n`, prefixes: [] },
  ]) {
    const initial = writeSource(name, contents.replaceAll("~", "Q"));
    const final = writeSource(name, contents);
    const edits = Array.from(contents.matchAll(/~/g), (match) => ({
      byte: match.index,
      deleteBytes: 1,
      insert: "~",
    }));
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      name,
      ...edits,
    )) {
      assertOccurrenceCount(output, "tilde_expansion", prefixes.length);
      let offset = 0;
      for (const prefix of prefixes) {
        const start = contents.indexOf(prefix, offset);
        const end = start + prefix.length;
        assertCstRange(output, `0:${start}-0:${end}`, "tilde_expansion");
        offset = end;
      }
    }
  }
});

test("sh: dynamic arithmetic retains later runtime fragments across edits", () => {
  for (const {
    name,
    prefix,
    fragment,
    suffix,
    parameters,
    arithmetic,
    commands,
    backquotes,
  } of [
    {
      name: "adjacent-parameters",
      prefix: "a$x",
      fragment: "$y",
      suffix: "",
      parameters: 2,
      arithmetic: 1,
      commands: 0,
      backquotes: 0,
    },
    {
      name: "braced-parameters",
      prefix: `a\${x}`,
      fragment: `\${y}`,
      suffix: "",
      parameters: 2,
      arithmetic: 1,
      commands: 0,
      backquotes: 0,
    },
    {
      name: "later-variable-suffix",
      prefix: "a$x + a",
      fragment: "$y",
      suffix: "",
      parameters: 2,
      arithmetic: 1,
      commands: 0,
      backquotes: 0,
    },
    {
      name: "parenthesized-parameters",
      prefix: "(a$x",
      fragment: "$y",
      suffix: ")",
      parameters: 2,
      arithmetic: 1,
      commands: 0,
      backquotes: 0,
    },
    {
      name: "later-command-substitution",
      prefix: "a$x",
      fragment: "$(echo y)",
      suffix: "",
      parameters: 1,
      arithmetic: 1,
      commands: 1,
      backquotes: 0,
    },
    {
      name: "later-arithmetic-expansion",
      prefix: "a$x",
      fragment: "$((1))",
      suffix: "",
      parameters: 1,
      arithmetic: 2,
      commands: 0,
      backquotes: 0,
    },
    {
      name: "later-backquote-substitution",
      prefix: "a$x",
      fragment: "`echo y`",
      suffix: "",
      parameters: 1,
      arithmetic: 1,
      commands: 0,
      backquotes: 1,
    },
  ]) {
    const initial = writeSource(
      `${name}-initial`,
      `echo $((${prefix}${suffix}))\n`,
    );
    const final = writeSource(
      `${name}-final`,
      `echo $((${prefix}${fragment}${suffix}))\n`,
    );
    const byte = 8 + prefix.length;
    for (const output of assertIncrementalEqualsFresh(initial, final, name, {
      byte,
      deleteBytes: 0,
      insert: fragment,
    })) {
      assertContains(output, "arithmetic_dynamic_expression\n");
      assertOccurrenceCount(output, "parameter_expansion\n", parameters);
      assertOccurrenceCount(output, "arithmetic_expansion\n", arithmetic);
      assertOccurrenceCount(output, "command_substitution\n", commands);
      assertOccurrenceCount(output, "backquote_substitution\n", backquotes);
      assertNotContains(output, "subshell");
    }
    assertIncrementalEqualsFresh(final, initial, `${name}-remove`, {
      byte,
      deleteBytes: fragment.length,
      insert: "",
    });
  }
});

test("sh: arithmetic viability follows edits through nested scanner callers", () => {
  for (const { name, initial, final, range, outerArithmetic } of [
    {
      name: "plain-substitution",
      initial: "echo $((1 $x))\n",
      final: "echo $((: $x))\n",
      range: "0:5-0:14",
      outerArithmetic: 0,
    },
    {
      name: "nested-arithmetic",
      initial: "echo $((1 + $((1 $x))))\n",
      final: "echo $((1 + $((: $x))))\n",
      range: "0:12-0:21",
      outerArithmetic: 1,
    },
    {
      name: "quoted-parameter-word",
      initial: `echo "\${value:-$((1 $x))}"\n`,
      final: `echo "\${value:-$((: $x))}"\n`,
      range: "0:15-0:24",
      outerArithmetic: 0,
    },
    {
      name: "here-document-body",
      initial: "cat <<END\n$((1 $x))\nEND\n",
      final: "cat <<END\n$((: $x))\nEND\n",
      range: "1:0-1:9",
      outerArithmetic: 0,
    },
    {
      name: "backquote-command",
      initial: "echo `echo $((1 $x))`\n",
      final: "echo `echo $((: $x))`\n",
      range: "0:11-0:20",
      outerArithmetic: 0,
    },
  ]) {
    const initialSource = writeSource(`${name}-viable`, initial);
    const finalSource = writeSource(`${name}-impossible`, final);
    const edits = [];
    for (
      let byte = initial.indexOf("1 $x");
      byte !== -1;
      byte = initial.indexOf("1 $x", byte + 1)
    ) {
      edits.push({ byte, deleteBytes: 1, insert: ":" });
    }
    for (const output of assertIncrementalEqualsFresh(
      initialSource,
      finalSource,
      `${name}-select-command-substitution`,
      ...edits,
    )) {
      assertCstRange(output, range, "command_substitution");
      assertOccurrenceCount(output, "arithmetic_expansion\n", outerArithmetic);
      assertOccurrenceCount(output, "command_substitution\n", 1);
    }
    for (const output of assertIncrementalEqualsFresh(
      finalSource,
      initialSource,
      `${name}-restore-arithmetic-expansion`,
      ...edits.map((edit) => ({ ...edit, insert: "1" })),
    )) {
      assertCstRange(output, range, "arithmetic_expansion");
      assertOccurrenceCount(
        output,
        "arithmetic_expansion\n",
        outerArithmetic + 1,
      );
      assertOccurrenceCount(output, "command_substitution\n", 0);
    }
  }
});

test("sh: backquote dollar prefixes change from expansions to text after edits", () => {
  for (const { name, prefix, suffix, leaf, width = 2 } of [
    { name: "argument", prefix: ": `: ", suffix: " `\n", leaf: "literal" },
    {
      name: "double-quoted",
      prefix: ': `: "',
      suffix: ' "`\n',
      leaf: "double_quote_text",
      width: 3,
    },
    {
      name: "parameter-word",
      prefix: ": `: ${x:-",
      suffix: " }`\n",
      leaf: "literal",
      width: 3,
    },
    {
      name: "quoted-parameter-word",
      prefix: ': `: "${x:-',
      suffix: ' }"`\n',
      leaf: "double_quote_text",
      width: 3,
    },
  ]) {
    const initial = writeSource(
      `backquote-dollar-${name}-expansion`,
      `${prefix}\\$x${suffix}`,
    );
    const final = writeSource(
      `backquote-dollar-${name}-text`,
      `${prefix}\\$${suffix}`,
    );
    const output = parseValidCst(final);
    assertCstRange(
      output,
      `0:${prefix.length}-0:${prefix.length + width}`,
      leaf,
    );
    assertNotContains(output, "escaped_character");
    assertNotContains(output, "double_quote_escape");
    assertIncrementalEqualsFresh(initial, final, `dollar-${name}-to-text`, {
      byte: prefix.length + 2,
      deleteBytes: 1,
      insert: "",
    });
    assertIncrementalEqualsFresh(
      final,
      initial,
      `dollar-${name}-to-expansion`,
      {
        byte: prefix.length + 2,
        deleteBytes: 0,
        insert: "x",
      },
    );
  }
});

test("sh: named tilde prefixes end before backquote continuations after edits", () => {
  for (const [name, prefix, suffix] of [
    ["argument", ": `: ", " :`\n"],
    ["assignment", ": `A=", " :`\n"],
    ["filename", ": `: >", " :`\n"],
    ["case-pattern", ": `case x in ", " ) :;; esac`\n"],
    ["for-wordlist", ": `for x in ", " ; do :; done`\n"],
  ]) {
    const initial = writeSource(
      `tilde-${name}-adjacent`,
      `${prefix}~user${suffix}`,
    );
    const final = writeSource(
      `tilde-${name}-continued`,
      `${prefix}~user${"\\".repeat(2)}\n${suffix}`,
    );
    const initialOutput = parseValidCst(initial);
    const output = parseValidCst(final);
    assertCstRange(
      initialOutput,
      `0:${prefix.length}-0:${prefix.length + 5}`,
      "tilde_expansion",
    );
    assertSameLogicalProjection(
      `continued tilde ${name}`,
      initialOutput,
      output,
    );
    assertCstRange(
      output,
      `0:${prefix.length + 1}-0:${prefix.length + 5}`,
      "tilde_user",
    );
    assertCstRange(
      output,
      `0:${prefix.length + 6}-0:${prefix.length + 7}`,
      "line_continuation",
    );
    assertIncrementalEqualsFresh(initial, final, `continue-tilde-${name}`, {
      byte: prefix.length + 5,
      deleteBytes: 0,
      insert: `${"\\".repeat(2)}\n`,
    });
    assertIncrementalEqualsFresh(final, initial, `join-tilde-${name}`, {
      byte: prefix.length + 5,
      deleteBytes: 3,
      insert: "",
    });
  }
});

test("sh: arithmetic source fragments retain classification after completion and repair", () => {
  for (const {
    name,
    expression,
    byte,
    replaced,
    replacement,
    completed,
    type,
  } of [
    {
      name: "hexadecimal-prefix",
      expression: `0x\${digits}`,
      byte: 10,
      replaced: `\${digits}`,
      replacement: "F",
      completed: "0xF",
      type: "arithmetic_number",
    },
    {
      name: "octal-suffix",
      expression: `\${prefix}08`,
      byte: 8,
      replaced: `\${prefix}`,
      replacement: "1",
      completed: "108",
      type: "arithmetic_number",
    },
    {
      name: "numeric-name-suffix",
      expression: `\${prefix}123abc`,
      byte: 8,
      replaced: `\${prefix}`,
      replacement: "a",
      completed: "a123abc",
      type: "arithmetic_variable",
    },
  ]) {
    const initialText = `echo $((${expression}))\n`;
    const initial = writeSource(`${name}-fragment`, initialText);
    const final = writeSource(`${name}-completed`, `echo $((${completed}))\n`);
    for (const output of assertIncrementalEqualsFresh(initial, final, name, {
      byte,
      deleteBytes: replaced.length,
      insert: replacement,
    })) {
      assertOccurrenceCount(output, "arithmetic_source_fragment", 0);
      assertCstRange(output, `0:8-0:${8 + completed.length}`, type);
    }
    for (const output of assertIncrementalEqualsFresh(final, initial, name, {
      byte,
      deleteBytes: replacement.length,
      insert: replaced,
    })) {
      assertOccurrenceCount(output, "arithmetic_source_fragment", 1);
      assertOccurrenceCount(output, "arithmetic_dynamic_expression", 1);
    }
    const closer = initialText.indexOf("}");
    const deletion = { byte: closer, deleteBytes: 1, insert: "" };
    const broken = writeSource(
      `${name}-missing-parameter-closer`,
      initialText.slice(0, closer) + initialText.slice(closer + 1),
    );
    parseRecoveryAfterEdits(initial, broken, name, deletion);
    for (const output of assertIncrementalEqualsFresh(
      initial,
      initial,
      `${name} repair`,
      deletion,
      { byte: closer, deleteBytes: 0, insert: "}" },
    )) {
      assertOccurrenceCount(output, "arithmetic_source_fragment", 1);
    }
  }
});

test("sh: arithmetic quote edits preserve classification across source contexts", () => {
  for (const [name, prefix, suffix] of [
    ["plain", "echo $((", "))\n"],
    ["double-quoted", 'echo "$((1+', '))"\n'],
    ["dynamic", "echo $((", "$x))\n"],
    ["parenthesized", "echo $(((", "+$x)))\n"],
    ["nested-arithmetic", "echo $((1+$((", "))))\n"],
    ["parameter-word", 'echo "${x:-$((', '))}"\n'],
    ["command", "echo $(echo $((", ")))\n"],
    ["backquote", "echo `echo $((", "))`\n"],
    ["here-document-body", "cat <<E\n$((", "))\nE\n"],
  ]) {
    const initial = writeSource(
      `${name}-arithmetic-expression`,
      `${prefix}1${suffix}`,
    );
    for (const quote of ["'", '"']) {
      const quoted = `${quote}1${quote}`;
      const final = writeSource(
        `${name}-arithmetic-quote-source`,
        prefix + quoted + suffix,
      );
      for (const output of assertIncrementalEqualsFresh(
        initial,
        final,
        `${name}-insert-arithmetic-quotes`,
        { byte: prefix.length, deleteBytes: 1, insert: quoted },
      )) {
        assertNodeCount(output, "arithmetic_source", 1);
        assertNodeCount(output, "arithmetic_source_fragment", 2);
      }
      for (const output of assertIncrementalEqualsFresh(
        final,
        initial,
        `${name}-remove-arithmetic-quotes`,
        { byte: prefix.length, deleteBytes: quoted.length, insert: "1" },
      )) {
        assertNodeCount(output, "arithmetic_source", 0);
      }
    }
  }

  const complete = 'echo BEFORE\necho $(("1"+2))\necho AFTER\n';
  const closed = writeSource("arithmetic-quote-source-closed", complete);
  const byte = complete.indexOf("))");
  const open = writeSource(
    "arithmetic-quote-source-open",
    complete.slice(0, byte) + complete.slice(byte + 2),
  );
  parseRecoveryAfterEdits(closed, open, "remove-arithmetic-source-closer", {
    byte,
    deleteBytes: 2,
    insert: "",
  });
  assertIncrementalEqualsFresh(
    open,
    closed,
    "restore-arithmetic-source-closer",
    {
      byte,
      deleteBytes: 0,
      insert: "))",
    },
  );
});

test("sh: a newline edit preserves dynamic arithmetic layout", () => {
  const dynamicSpace = writeSource(
    "arithmetic-dynamic-space",
    lines(': "$(($x y))"'),
  );
  const dynamicNewline = writeSource(
    "arithmetic-dynamic-newline",
    lines(': "$(($x', 'y))"'),
  );
  const [, dynamicOutput] = assertIncrementalEqualsFresh(
    dynamicSpace,
    dynamicNewline,
    "arithmetic-dynamic-space-to-newline",
    { byte: 8, deleteBytes: 1, insert: "\n" },
  );
  assertCstRange(dynamicOutput, "0:6-1:1", "arithmetic_dynamic_expression");
});

test("sh: expansion dollars stay expansions after recovery edits", () => {
  const dollarInitial = writeSource(
    "expansion-dollar-initial",
    lines('echo "$' + "{x:-$'text'}\""),
  );
  const dollarFinal = writeSource(
    "expansion-dollar-final",
    lines('ech*o "$' + "{a=x$" + "{x:-y}:-$'text'}\""),
  );
  assertIncrementalEqualsFresh(
    dollarInitial,
    dollarFinal,
    "expansion-dollar",
    { byte: 3, deleteBytes: 0, insert: "*" },
    { byte: 10, deleteBytes: 0, insert: `\${x:-y}` },
    { byte: 9, deleteBytes: 0, insert: "a=" },
  );
});

test("sh: bracket range ownership follows endpoint and hyphen edits", () => {
  for (const { name, before, after, edits, undo } of [
    {
      name: "extend-chain",
      before: "[a-c-e]",
      after: "[a-c-e-g]",
      edits: [{ byte: 6, deleteBytes: 0, insert: "-g" }],
      undo: [{ byte: 6, deleteBytes: 2, insert: "" }],
    },
    {
      name: "complete-range",
      before: "[a-]",
      after: "[a-z]",
      edits: [{ byte: 3, deleteBytes: 0, insert: "z" }],
      undo: [{ byte: 3, deleteBytes: 1, insert: "" }],
    },
    {
      name: "hyphen-endpoint",
      before: "[a-b--]",
      after: "[a-b--c]",
      edits: [{ byte: 6, deleteBytes: 0, insert: "c" }],
      undo: [{ byte: 6, deleteBytes: 1, insert: "" }],
    },
    {
      name: "shift-endpoint",
      before: "[a-c-e]",
      after: "[a--c-e]",
      edits: [{ byte: 3, deleteBytes: 0, insert: "-" }],
      undo: [{ byte: 3, deleteBytes: 1, insert: "" }],
    },
    {
      name: "class-to-collating",
      before: "[a-[:x:]]",
      after: "[a-[.x.]]",
      edits: [
        { byte: 4, deleteBytes: 1, insert: "." },
        { byte: 6, deleteBytes: 1, insert: "." },
      ],
      undo: [
        { byte: 4, deleteBytes: 1, insert: ":" },
        { byte: 6, deleteBytes: 1, insert: ":" },
      ],
    },
    {
      name: "equivalence-to-collating",
      before: "[a-[=x=]]",
      after: "[a-[.x.]]",
      edits: [
        { byte: 4, deleteBytes: 1, insert: "." },
        { byte: 6, deleteBytes: 1, insert: "." },
      ],
      undo: [
        { byte: 4, deleteBytes: 1, insert: "=" },
        { byte: 6, deleteBytes: 1, insert: "=" },
      ],
    },
  ]) {
    for (const [context, prefix, suffix] of [
      ["word", "printf ", "\n"],
      ["parameter", ': "${v#', '}"\n'],
    ]) {
      const initial = writeSource(
        `${name}-${context}-initial`,
        prefix + before + suffix,
      );
      const final = writeSource(
        `${name}-${context}-final`,
        prefix + after + suffix,
      );
      const withPrefix = ({ byte, deleteBytes, insert }) => ({
        byte: prefix.length + byte,
        deleteBytes,
        insert,
      });
      assertIncrementalEqualsFresh(
        initial,
        final,
        `${name}-${context}`,
        ...edits.map(withPrefix),
      );
      assertIncrementalEqualsFresh(
        final,
        initial,
        `undo-${name}-${context}`,
        ...undo.map(withPrefix),
      );
    }
  }

  const initial = writeSource("range-unclosed-quote", 'printf [a-"z]\n');
  const final = writeSource("range-repaired-quote", 'printf [a-"z"]\n');
  assertIncrementalEqualsFresh(initial, final, "repair-range-endpoint-quote", {
    byte: 12,
    deleteBytes: 0,
    insert: '"',
  });
});

test("sh: bracket fallback remains stable across complete and incomplete edits", () => {
  const bracketUnclosed = writeSource("bracket-unclosed", lines("printf [abc"));
  const bracketClosed = writeSource("bracket-closed", lines("printf [abc]"));
  const bracketRange = writeSource("bracket-range", lines("printf [a-z]"));
  const bracketUnclosedOutput = parseValidCst(bracketUnclosed);
  assertCstRange(bracketUnclosedOutput, "0:7-0:11", "literal `[abc`");
  assertIncrementalEqualsFresh(
    bracketUnclosed,
    bracketClosed,
    "complete-bracket-expression",
    { byte: 11, deleteBytes: 0, insert: "]" },
  );
  assertIncrementalEqualsFresh(
    bracketClosed,
    bracketUnclosed,
    "unclose-bracket-expression",
    { byte: 11, deleteBytes: 1, insert: "" },
  );
  assertIncrementalEqualsFresh(
    bracketClosed,
    bracketRange,
    "bracket-list-to-range",
    { byte: 9, deleteBytes: 2, insert: "-z" },
  );

  const specialUnclosed = writeSource(
    "special-bracket-unclosed",
    lines("printf [[."),
  );
  const specialClosed = writeSource(
    "special-bracket-closed",
    lines("printf [[.x.]]"),
  );
  assertIncrementalEqualsFresh(
    specialUnclosed,
    specialClosed,
    "complete-collating-symbol-bracket-expression",
    { byte: 10, deleteBytes: 0, insert: "x.]]" },
  );
  assertIncrementalEqualsFresh(
    specialClosed,
    specialUnclosed,
    "unclose-collating-symbol-bracket-expression",
    { byte: 10, deleteBytes: 4, insert: "" },
  );

  const specialSuffixInitial = writeSource(
    "special-suffix-initial",
    lines("printf [[:alpha:]"),
  );
  const specialSuffixFinal = writeSource(
    "special-suffix-final",
    lines("printf [[:alpha:]]"),
  );
  assertIncrementalEqualsFresh(
    specialSuffixInitial,
    specialSuffixFinal,
    "complete-special-suffix-outer-bracket",
    { byte: 17, deleteBytes: 0, insert: "]" },
  );
  assertIncrementalEqualsFresh(
    specialSuffixFinal,
    specialSuffixInitial,
    "restore-special-suffix-literal-prefix",
    { byte: 17, deleteBytes: 1, insert: "" },
  );

  const operatorSuffixInitial = writeSource(
    "operator-suffix-initial",
    lines('printf [a"x"[.]'),
  );
  const operatorSuffixFinal = writeSource(
    "operator-suffix-final",
    lines('printf [a"x"*[.]'),
  );
  assertIncrementalEqualsFresh(
    operatorSuffixInitial,
    operatorSuffixFinal,
    "insert-operator-before-completed-bracket-suffix",
    { byte: 12, deleteBytes: 0, insert: "*" },
  );
  assertIncrementalEqualsFresh(
    operatorSuffixFinal,
    operatorSuffixInitial,
    "delete-operator-before-completed-bracket-suffix",
    { byte: 12, deleteBytes: 1, insert: "" },
  );

  const terminalBracketInitial = writeSource(
    "terminal-bracket-initial",
    lines("echo [!]", "next"),
  );
  const terminalBracketFinal = writeSource(
    "terminal-bracket-final",
    lines("echo [!]\\", "", "next"),
  );
  assertIncrementalEqualsFresh(
    terminalBracketInitial,
    terminalBracketFinal,
    "insert-terminal-bracket-continuation",
    { byte: 8, deleteBytes: 0, insert: "\\\n" },
  );
  assertIncrementalEqualsFresh(
    terminalBracketFinal,
    terminalBracketInitial,
    "delete-terminal-bracket-continuation",
    { byte: 8, deleteBytes: 2, insert: "" },
  );

  const pipelineMergeInitial = writeSource(
    "bracket-name-pipeline-merge-initial",
    lines("[a] x |i"),
  );
  const pipelineMergeFinal = writeSource(
    "bracket-name-pipeline-merge-final",
    lines("[a] x i"),
  );
  assertIncrementalEqualsFresh(
    pipelineMergeInitial,
    pipelineMergeFinal,
    "delete-pipe-merging-bracket-command-suffix",
    { byte: 6, deleteBytes: 1, insert: "" },
  );

  const newlineMergeInitial = writeSource(
    "bracket-name-newline-merge-initial",
    lines("[a] x ", "i"),
  );
  const newlineMergeFinal = writeSource(
    "bracket-name-newline-merge-final",
    lines("[a] x i"),
  );
  assertIncrementalEqualsFresh(
    newlineMergeInitial,
    newlineMergeFinal,
    "delete-newline-merging-bracket-command-suffix",
    { byte: 6, deleteBytes: 1, insert: "" },
  );
  const quotedBracket = writeSource("bracket-dollar-quoted", lines(": [$']'"));
  const escapedQuoteBracket = writeSource(
    "bracket-dollar-escaped-quote",
    lines(": [$'\\']'"),
  );
  const closedEscapedQuoteBracket = writeSource(
    "bracket-dollar-escaped-quote-closed",
    lines(": [$'\\']']"),
  );
  const escapedQuoteOutput = parseValidCst(escapedQuoteBracket);
  assertNotContains(escapedQuoteOutput, "pattern_bracket_source");
  assertCstRange(escapedQuoteOutput, "0:2-0:3", "literal");
  assertCstRange(escapedQuoteOutput, "0:3-0:9", "dollar_single_quoted");
  assertCstRange(escapedQuoteOutput, "0:5-0:7", "dollar_single_quote_escape");
  assertCstRange(
    parseValidCst(closedEscapedQuoteBracket),
    "0:2-0:10",
    "pattern_bracket_source",
  );
  assertIncrementalEqualsFresh(
    quotedBracket,
    escapedQuoteBracket,
    "insert-escaped-apostrophe-before-quoted-bracket",
    { byte: 5, deleteBytes: 0, insert: "\\'" },
  );
  assertIncrementalEqualsFresh(
    escapedQuoteBracket,
    quotedBracket,
    "remove-escaped-apostrophe-before-quoted-bracket",
    { byte: 5, deleteBytes: 2, insert: "" },
  );
  assertIncrementalEqualsFresh(
    escapedQuoteBracket,
    closedEscapedQuoteBracket,
    "close-bracket-after-dollar-quoted-apostrophe",
    { byte: 9, deleteBytes: 0, insert: "]" },
  );
  assertIncrementalEqualsFresh(
    closedEscapedQuoteBracket,
    escapedQuoteBracket,
    "remove-bracket-after-dollar-quoted-apostrophe",
    { byte: 9, deleteBytes: 1, insert: "" },
  );
  const arithmeticBracket = writeSource(
    "bracket-arithmetic-member",
    lines(": [$((case))] arg >out"),
  );
  const fallbackBracket = writeSource(
    "bracket-command-fallback-member",
    lines(": [$((case x in x)esac))] arg >out"),
  );
  for (const {
    initial,
    final,
    name,
    edit,
    member,
    end,
    argument,
    redirect,
  } of [
    {
      initial: arithmeticBracket,
      final: fallbackBracket,
      name: "arithmetic-member-to-command-fallback",
      edit: { byte: 10, deleteBytes: 0, insert: " x in x)esac" },
      member: "command_substitution",
      end: 24,
      argument: "0:26-0:29",
      redirect: "0:30-0:34",
    },
    {
      initial: fallbackBracket,
      final: arithmeticBracket,
      name: "command-fallback-member-to-arithmetic",
      edit: { byte: 10, deleteBytes: 12, insert: "" },
      member: "arithmetic_expansion",
      end: 12,
      argument: "0:14-0:17",
      redirect: "0:18-0:22",
    },
  ]) {
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      name,
      edit,
    )) {
      assertCstRange(output, `0:2-0:${end + 1}`, "pattern_bracket_source");
      assertCstDirectChildRange(
        output,
        `0:3-0:${end}`,
        "members: pattern_bracket_members_source",
        `0:3-0:${end}`,
        `member: ${member}`,
      );
      assertCstDirectChildRange(
        output,
        `0:3-0:${end}`,
        `member: ${member}`,
        "0:3-0:4",
        '"$"',
      );
      assertCstDirectChildRange(
        output,
        `0:3-0:${end}`,
        `member: ${member}`,
        "0:4-0:5",
        '"("',
      );
      assertCstRange(output, argument, "word: word");
      assertCstRange(output, redirect, "redirect: io_redirect");
    }
  }

  const unclosedFallbackBracket = writeSource(
    "bracket-command-fallback-unclosed",
    lines(": [$((case x in x)esac)) arg >out"),
  );
  for (const output of assertIncrementalEqualsFresh(
    fallbackBracket,
    unclosedFallbackBracket,
    "unclose-bracket-after-command-fallback",
    { byte: 24, deleteBytes: 1, insert: "" },
  )) {
    assertNotContains(output, "pattern_bracket_source");
    assertCstRange(output, "0:2-0:3", "literal");
    assertCstRange(output, "0:3-0:24", "command_substitution");
    assertCstRange(output, "0:25-0:28", "word: word");
    assertCstRange(output, "0:29-0:33", "redirect: io_redirect");
  }
  for (const output of assertIncrementalEqualsFresh(
    unclosedFallbackBracket,
    fallbackBracket,
    "restore-bracket-after-command-fallback",
    { byte: 24, deleteBytes: 0, insert: "]" },
  )) {
    assertCstRange(output, "0:2-0:25", "pattern_bracket_source");
    assertCstRange(output, "0:3-0:24", "member: command_substitution");
  }
});

test("sh: nested arithmetic classification follows edits and recovery", () => {
  const fixtures = [
    {
      name: "structured-to-dynamic-inner-expression",
      initial: ": $(( $((1 + 2)) + $((3)) ))\n",
      remove: "+",
      insert: "$op",
      expected: "arithmetic_dynamic_expression",
    },
    {
      name: "parameter-word-has-an-independent-arithmetic-context",
      initial: ": $(( $((1)) + $value + $((4)) ))\n",
      remove: "$value",
      insert: `\${value:-$((2 $op 3))}`,
      expected: "parameter_word",
    },
    {
      name: "command-substitution-fallback-inside-arithmetic",
      initial: ": $(( $((1)) + $((2)) ))\n",
      remove: "1",
      insert: "echo 1",
      expected: "command_substitution",
    },
    {
      name: "repair-an-incomplete-outer-expression",
      initial: ": $(( $((1)) + $((2)) \n",
      remove: "\n",
      insert: "))\n",
      expected: "arithmetic_binary_expression",
    },
    {
      name: "repair-a-broken-inner-expression",
      initial: ": $(( $((1)) + $((#)) )) $((3 $op 4))\n",
      remove: "#",
      insert: "2",
      expected: "arithmetic_dynamic_expression",
    },
    {
      name: "here-document-body-has-an-independent-arithmetic-context",
      initial: ": $(( $((1)) + $value + $((4)) ))\n",
      remove: "$value",
      insert: "$(cat <<E\n$((2 $op 3))\nE\n)",
      expected: "here_document_body",
    },
  ];
  for (const fixture of fixtures) {
    const offset = fixture.initial.indexOf(fixture.remove);
    const edit = {
      byte: offset,
      deleteBytes: fixture.remove.length,
      insert: fixture.insert,
    };
    const initial = writeSource(`${fixture.name}-initial`, fixture.initial);
    const final = writeSource(
      `${fixture.name}-final`,
      applyEdits(Buffer.from(fixture.initial), [edit]),
    );
    const [, output] = assertIncrementalEqualsFresh(
      initial,
      final,
      fixture.name,
      edit,
    );
    assertContains(output, fixture.expected);
  }
});

test("sh: hash parameter word repairs and operator edits match a fresh parse", () => {
  for (const { name, expression, offset, count } of [
    {
      name: "quoted-empty-alternative",
      expression: `\${#+''}`,
      offset: 4,
      count: 2,
    },
    {
      name: "quoted-empty-assignment",
      expression: `\${#=''}`,
      offset: 4,
      count: 2,
    },
    { name: "colon-alternative", expression: `\${#:+}`, offset: 3, count: 1 },
  ]) {
    const initialText = `echo ${expression}\nafter\n`;
    const byte = 5 + offset;
    const initial = writeSource(`${name}-complete`, initialText);
    const broken = writeSource(
      `${name}-missing-word`,
      initialText.slice(0, byte) + initialText.slice(byte + count),
    );
    for (const output of parseRecoveryAfterEdits(initial, broken, name, {
      byte,
      deleteBytes: count,
      insert: "",
    })) {
      assert.ok(hasRecovery(output), `${name}: missing word must be rejected`);
    }
    assertIncrementalEqualsFresh(broken, initial, `${name}-restore`, {
      byte,
      deleteBytes: 0,
      insert: initialText.slice(byte, byte + count),
    });
  }
  const initial = writeSource("hash-suffix-pattern", `echo \${#%}\n`);
  const final = writeSource("hash-length", `echo \${#?}\n`);
  for (const output of assertIncrementalEqualsFresh(
    initial,
    final,
    "pattern-to-length",
    { byte: 8, deleteBytes: 1, insert: "?" },
  )) {
    assertContains(output, "parameter_length_operator `#`");
    assertContains(output, "special_parameter `?`");
  }
  for (const output of assertIncrementalEqualsFresh(
    final,
    initial,
    "length-to-pattern",
    { byte: 8, deleteBytes: 1, insert: "%" },
  )) {
    assertContains(output, "parameter_pattern_operator `%`");
    assertNotContains(output, "parameter_length_operator");
  }
});

test("sh: backquote run edits expose complete escapes before ordinary text", () => {
  for (const [
    name,
    initialText,
    finalText,
    offset,
    escapeRange,
    escapeNode,
    literalRange,
    literalNode,
  ] of [
    [
      "word",
      ": `: \\\\q`\n",
      ": `: \\\\\\q`\n",
      5,
      "0:5-0:8",
      "escaped_character",
      "0:8-0:9",
      "literal",
    ],
    [
      "double-quote",
      ': `: "\\\\q"`\n',
      ': `: "\\\\\\q"`\n',
      6,
      "0:6-0:9",
      "double_quote_escape",
      "0:9-0:10",
      "double_quote_text",
    ],
    [
      "here-document",
      ": `cat <<EOF\n\\\\q\nEOF\n`\n",
      ": `cat <<EOF\n\\\\\\q\nEOF\n`\n",
      13,
      "1:0-1:3",
      "here_document_escape",
      "1:3-1:4",
      "here_document_text",
    ],
  ]) {
    const initial = writeSource(`${name}-paired-run`, initialText);
    const final = writeSource(`${name}-ordinary-tail`, finalText);
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `${name}-grow-ordinary-run`,
      { byte: offset, deleteBytes: 0, insert: "\\" },
    )) {
      assertCstRange(output, escapeRange, escapeNode);
      assertCstRange(output, literalRange, literalNode);
    }
    assertIncrementalEqualsFresh(
      final,
      initial,
      `${name}-shrink-ordinary-run`,
      { byte: offset, deleteBytes: 1, insert: "" },
    );
  }
});

test("sh: an opening-blank edit preserves nested case and bracket structure", () => {
  const initial = writeSource(
    "nested-case-with-opening-blank",
    lines(": [$(: $( case x in x) :;; esac))]"),
  );
  const final = writeSource(
    "nested-case-without-opening-blank",
    lines(": [$(: $(case x in x) :;; esac))]"),
  );
  for (const output of assertIncrementalEqualsFresh(
    initial,
    final,
    "remove-nested-command-opening-blank",
    { byte: 9, deleteBytes: 1, insert: "" },
  )) {
    assertCstRange(output, "0:2-0:33", "pattern_bracket_source");
  }
  for (const output of assertIncrementalEqualsFresh(
    final,
    initial,
    "restore-nested-command-opening-blank",
    { byte: 9, deleteBytes: 0, insert: " " },
  )) {
    assertCstRange(output, "0:2-0:34", "pattern_bracket_source");
  }
});

test("sh: editing enclosing quotes updates backquote command word structure", () => {
  const initialText = 'echo `printf %s \\"a b\\"`\n';
  const finalText = 'echo "`printf %s \\"a b\\"`"\n';
  const initial = writeSource(
    "backquote-without-enclosing-quotes",
    initialText,
  );
  const final = writeSource("backquote-with-enclosing-quotes", finalText);
  const outputs = assertIncrementalEqualsFresh(
    initial,
    final,
    "insert enclosing quotes",
    { byte: initialText.length - 1, deleteBytes: 0, insert: '"' },
    { byte: 5, deleteBytes: 0, insert: '"' },
  );
  for (const output of outputs) assertOccurrenceCount(output, "word: word", 3);
  const restored = assertIncrementalEqualsFresh(
    final,
    initial,
    "remove enclosing quotes",
    { byte: finalText.length - 2, deleteBytes: 1, insert: "" },
    { byte: 5, deleteBytes: 1, insert: "" },
  );
  for (const output of restored) assertOccurrenceCount(output, "word: word", 4);

  for (const {
    name,
    initialText,
    finalText,
    offset,
    quoteRange,
    escapeRanges,
    quoteNode = "dollar_single_quoted",
    parameterRange,
  } of [
    {
      name: "plain",
      initialText: ": `: $'\\''`",
      finalText: ": `: $'\\\\''`",
      offset: 7,
      quoteRange: "0:5-0:11",
      escapeRanges: ["0:7-0:10"],
    },
    {
      name: "quoted",
      initialText: ": \"`: $'\\''`\"",
      finalText: ": \"`: $'\\\\''`\"",
      offset: 8,
      quoteRange: "0:6-0:12",
      escapeRanges: ["0:8-0:11"],
    },
    {
      name: "nested",
      initialText: ": \"`: \\`: $'\\\\\\''\\``\"",
      finalText: ": \"`: \\`: $'\\\\\\\\''\\``\"",
      offset: 12,
      quoteRange: "0:10-0:18",
      escapeRanges: ["0:12-0:17"],
    },
    {
      name: "paired",
      initialText: ": `: $'\\\\\\\\\\''`",
      finalText: ": `: $'\\\\\\\\\\\\''`",
      offset: 7,
      quoteRange: "0:5-0:15",
      escapeRanges: ["0:7-0:11", "0:11-0:14"],
    },
    {
      name: "control",
      initialText: ": `: $'\\c\\\\\\\\'`",
      finalText: ": `: $'\\\\c\\\\\\\\'`",
      offset: 7,
      quoteRange: "0:5-0:15",
      escapeRanges: ["0:7-0:14"],
    },
    {
      name: "nested-control",
      initialText: ": \"`: \\`: $'\\\\\\c\\\\\\\\\\\\\\\\'\\``\"",
      finalText: ": \"`: \\`: $'\\\\\\\\c\\\\\\\\\\\\\\\\'\\``\"",
      offset: 12,
      quoteRange: "0:10-0:26",
      escapeRanges: ["0:12-0:25"],
    },
    {
      name: "escaped-opener",
      initialText: ": `: $'\\\\''`",
      finalText: ": `: \\$'\\\\''`",
      offset: 5,
      quoteRange: "0:5-0:12",
      escapeRanges: ["0:8-0:11"],
    },
    {
      name: "double-quote-text",
      initialText: "echo `a \"$'x'\"`",
      finalText: "echo `a \"\\$'x'\"`",
      offset: 9,
      quoteRange: "0:8-0:15",
      escapeRanges: [],
      quoteNode: "double_quoted",
    },
    {
      name: "parameter-word-text",
      initialText: 'echo `a "$' + "{x:-$'x'}\"`",
      finalText: 'echo `a "$' + "{x:-\\$'x'}\"`",
      offset: 14,
      quoteRange: "0:8-0:21",
      escapeRanges: [],
      quoteNode: "double_quoted",
      parameterRange: "0:9-0:20",
    },
  ]) {
    const initial = writeSource(
      `backquote-dollar-quote-${name}-initial`,
      lines(initialText),
    );
    const final = writeSource(
      `backquote-dollar-quote-${name}-final`,
      lines(finalText),
    );
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `insert-backquote-dollar-quote-${name}-escape`,
      { byte: offset, deleteBytes: 0, insert: "\\" },
    )) {
      assertCstRange(output, quoteRange, quoteNode);
      assertOccurrenceCount(
        output,
        "dollar_single_quoted",
        quoteNode === "dollar_single_quoted" ? 1 : 0,
      );
      if (quoteNode === "double_quoted") {
        assertContains(output, "double_quote_text");
        assertOccurrenceCount(
          output,
          "parameter_expansion",
          parameterRange === undefined ? 0 : 1,
        );
        if (parameterRange !== undefined) {
          assertCstRange(output, parameterRange, "parameter_expansion");
        }
      }
      assertOccurrenceCount(
        output,
        "dollar_single_quote_escape",
        escapeRanges.length,
      );
      for (const range of escapeRanges) {
        assertCstRange(output, range, "dollar_single_quote_escape");
      }
    }
    for (const output of assertIncrementalEqualsFresh(
      final,
      initial,
      `delete-backquote-dollar-quote-${name}-escape`,
      { byte: offset, deleteBytes: 1, insert: "" },
    )) {
      assertOccurrenceCount(
        output,
        "dollar_single_quoted",
        quoteNode === "dollar_single_quoted" ? 1 : 0,
      );
    }
  }
});

test("sh: a quoted-parameter apostrophe edit preserves bracket structure", () => {
  const initial = writeSource(
    "quoted-parameter-bracket-before-apostrophe-edit",
    lines(": $" + '{v#["$' + '{x-a}"]}'),
  );
  const final = writeSource(
    "quoted-parameter-bracket-after-apostrophe-edit",
    lines(": $" + '{v#["$' + "{x-'}\"]}"),
  );
  assertIncrementalEqualsFresh(
    initial,
    final,
    "quoted-parameter-apostrophe-retains-bracket",
    { byte: 12, deleteBytes: 1, insert: "'" },
  );
});

test("sh: enclosing backquote escape runs keep bracket classification across edits", () => {
  for (const [
    name,
    initialSource,
    finalSource,
    edit,
    restore,
    quoteRange,
    escapeRange,
  ] of [
    [
      "apostrophe",
      ": `: [a-$'x']`\n",
      ": `: [a-$'\\\\'']`\n",
      { byte: 10, deleteBytes: 1, insert: "\\\\'" },
      { byte: 10, deleteBytes: 3, insert: "x" },
      "0:8-0:14",
      "0:10-0:13",
    ],
    [
      "backslash",
      ": `: [a-$'x']`\n",
      ": `: [a-$'\\\\\\\\']`\n",
      { byte: 10, deleteBytes: 1, insert: "\\\\\\\\" },
      { byte: 10, deleteBytes: 4, insert: "x" },
      "0:8-0:15",
      "0:10-0:14",
    ],
    [
      "nested-apostrophe",
      ": `: \\`: [a-$'x']\\``\n",
      ": `: \\`: [a-$'\\\\\\\\'']\\``\n",
      { byte: 14, deleteBytes: 1, insert: "\\\\\\\\'" },
      { byte: 14, deleteBytes: 5, insert: "x" },
      "0:12-0:20",
      "0:14-0:19",
    ],
  ]) {
    const initial = writeSource(
      `bracket-dollar-quote-${name}-initial`,
      initialSource,
    );
    const final = writeSource(
      `bracket-dollar-quote-${name}-final`,
      finalSource,
    );
    for (const output of assertIncrementalEqualsFresh(
      initial,
      final,
      `escape-bracket-dollar-quote-${name}`,
      edit,
    )) {
      assertCstRange(output, quoteRange, "end: dollar_single_quoted");
      assertCstRange(output, escapeRange, "dollar_single_quote_escape");
      assertOccurrenceCount(output, "pattern_bracket_range_source", 1);
    }
    assertIncrementalEqualsFresh(
      final,
      initial,
      `restore-bracket-dollar-quote-${name}`,
      restore,
    );
  }

  const escapedClose = writeSource(
    "backquote-bracket-escaped-close",
    "echo `echo [\\\\]`\n",
  );
  const closingBracket = writeSource(
    "backquote-bracket-closing",
    "echo `echo [\\\\\\]`\n",
  );
  assertIncrementalEqualsFresh(
    escapedClose,
    closingBracket,
    "backquote-bracket-grow",
    { byte: 14, deleteBytes: 0, insert: "\\" },
  );
  assertIncrementalEqualsFresh(
    closingBracket,
    escapedClose,
    "backquote-bracket-shrink",
    { byte: 14, deleteBytes: 1, insert: "" },
  );
  for (const { name, plainSource, escapedSource, offset, openerRange } of [
    {
      name: "unquoted",
      plainSource: lines(": `: [$(cat <<X", "]", "X", ")]`"),
      escapedSource: lines(": `: [$(cat <<\\\\X", "]", "X", ")]`"),
      offset: 14,
      openerRange: "0:5-0:6",
    },
    {
      name: "double-quoted",
      plainSource: lines(': "`: [$(cat <<X', "]", "X", ')]`"'),
      escapedSource: lines(': "`: [$(cat <<\\\\X', "]", "X", ')]`"'),
      offset: 15,
      openerRange: "0:6-0:7",
    },
  ]) {
    const plain = writeSource(`bracket-heredoc-${name}-plain`, plainSource);
    const escaped = writeSource(
      `bracket-heredoc-${name}-escaped`,
      escapedSource,
    );
    const escapedOutput = parseValidCst(escaped);
    assertCstRange(
      escapedOutput,
      `${openerRange.split("-", 1)[0]}-3:2`,
      "pattern_bracket_source",
    );
    assertCstRange(escapedOutput, "1:0-2:0", "quoted_here_document_body");
    assertCstRange(escapedOutput, "2:0-3:0", "here_document_end");
    assertIncrementalEqualsFresh(
      plain,
      escaped,
      `fold-backquote-bracket-heredoc-delimiter-${name}`,
      { byte: offset, deleteBytes: 0, insert: "\\\\" },
    );
    assertIncrementalEqualsFresh(
      escaped,
      plain,
      `unquote-backquote-bracket-heredoc-delimiter-${name}`,
      { byte: offset, deleteBytes: 2, insert: "" },
    );

    const closer = escapedSource.lastIndexOf("]");
    const unclosed = writeSource(
      `bracket-heredoc-${name}-unclosed`,
      escapedSource.slice(0, closer) + escapedSource.slice(closer + 1),
    );
    const unclosedOutput = parseValidCst(unclosed);
    assertNotContains(unclosedOutput, "pattern_bracket_source");
    assertCstRange(unclosedOutput, openerRange, "literal");
    assertIncrementalEqualsFresh(
      escaped,
      unclosed,
      `remove-bracket-after-backquote-heredoc-${name}`,
      { byte: closer, deleteBytes: 1, insert: "" },
    );
    assertIncrementalEqualsFresh(
      unclosed,
      escaped,
      `restore-bracket-after-backquote-heredoc-${name}`,
      { byte: closer, deleteBytes: 0, insert: "]" },
    );
  }
});

test("sh: word classification stays fresh-equivalent when static boundaries change", () => {
  for (const fixture of [
    {
      name: "quoted declaration name",
      source: '"exporx" X=~\n',
      edit: { byte: 6, deleteBytes: 1, insert: "t" },
      nodes: [
        ["assignment_value", 0, 1],
        ["tilde_expansion", 0, 1],
      ],
    },
    {
      name: "empty quote after tilde user",
      source: ": ~root/tail\n",
      edit: { byte: 7, deleteBytes: 0, insert: '""' },
      nodes: [["tilde_expansion", 1, 0]],
    },
    {
      name: "caret negation after empty quotes",
      source: ": [''^a]\n",
      edit: { byte: 3, deleteBytes: 2, insert: "" },
      nodes: [["pattern_bracket_negation_source", 1, 1]],
    },
    {
      name: "single quoted continuation is content rather than an empty quote",
      source: ": ['\\\n'^a]\n",
      edit: { byte: 4, deleteBytes: 2, insert: "" },
      nodes: [["pattern_bracket_negation_source", 0, 1]],
    },
    {
      name: "filename slash replaces a range operator",
      source: ": [a-b]\n",
      edit: { byte: 4, deleteBytes: 1, insert: "/" },
      nodes: [["pattern_bracket_source", 1, 0]],
    },
    {
      name: "quoted slash exposes filename wildcard",
      source: ': [a*"x"b[xy]\n',
      edit: { byte: 6, deleteBytes: 1, insert: "/" },
      nodes: [
        ["pattern_bracket_source", 1, 1],
        ["pattern_star_source", 0, 1],
      ],
    },
    {
      name: "case pattern and nested command use separate slash contexts",
      source: "case x in $(printf [a-b])[a/b]) :;; esac\n",
      edit: { byte: 20, deleteBytes: 1, insert: "/" },
      nodes: [["pattern_bracket_source", 2, 1]],
    },
  ]) {
    const initial = writeSource(`${fixture.name}-before`, fixture.source);
    const final = writeSource(
      `${fixture.name}-after`,
      applyEdits(fixture.source, [fixture.edit]).toString(),
    );
    const inverse = {
      byte: fixture.edit.byte,
      deleteBytes: Buffer.byteLength(fixture.edit.insert),
      insert: Buffer.from(fixture.source)
        .subarray(
          fixture.edit.byte,
          fixture.edit.byte + fixture.edit.deleteBytes,
        )
        .toString(),
    };
    for (const { before, after, edit, expectedIndex } of [
      { before: initial, after: final, edit: fixture.edit, expectedIndex: 2 },
      { before: final, after: initial, edit: inverse, expectedIndex: 1 },
    ]) {
      for (const output of assertIncrementalEqualsFresh(
        before,
        after,
        fixture.name,
        edit,
      )) {
        for (const nodes of fixture.nodes) {
          assertNodeCount(output, nodes[0], nodes[expectedIndex]);
        }
      }
    }
  }
});
