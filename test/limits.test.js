import assert from "node:assert/strict";
import { test } from "node:test";
import {
  assertIncrementalEqualsFresh,
  assertRepeatedColdParse,
  assertValid,
  runParse,
  writeSource,
} from "./support/parser.js";
import { scalingWorkloads } from "./support/workloads.js";

test("sh: parser rejects a timeout as structural recovery", () => {
  const commandCount = 10_000;
  const forcedTimeoutMicros = 1;
  const source = writeSource("timeout-guard", ":\n".repeat(commandCount));
  assert.throws(() =>
    runParse({
      description: "timeout guard",
      mode: "recovery",
      source,
      timeoutMicros: forcedTimeoutMicros,
    }),
  );
});

test("sh: parser resource bounds preserve complete roots and deterministic recovery", async (context) => {
  const completionOnly = { completionOnly: true };
  const arithmeticDepth = 2_000;
  const unmatchedBracketCount = 80_000;
  const bracketMemberCount = 16_000;
  const bracketGroupCount = 4_000;
  const incompleteClassCount = 4_000;
  const continuationCount = 20_000;
  const bodyParameterCount = 16_000;
  const pendingDocumentCount = 600;
  const maximumNestedDocuments = 44;
  const excessDocumentDepth = 300;
  const backquoteDepth = 6;
  const largeValidSources = [
    [
      "deep-arithmetic-expansions",
      `echo ${"$((".repeat(arithmeticDepth)}1${"))".repeat(arithmeticDepth)}\n`,
    ],
    ["unmatched-brackets", `printf ${"[".repeat(unmatchedBracketCount)}\n`],
    ["long-bracket-list", `printf [${"a".repeat(bracketMemberCount)}]\n`],
    ["repeated-brackets", `printf ${"[abc]".repeat(bracketGroupCount)}\n`],
    [
      "repeated-incomplete-special-brackets",
      `printf [${"[:alpha:]".repeat(incompleteClassCount)}\n`,
    ],
    [
      "continued-blank-lines",
      `printf value ${"\\\n".repeat(continuationCount)}after\n`,
    ],
    [
      "continued-pipe-linebreak",
      `first|${"\\\n".repeat(continuationCount)}next\n`,
    ],
    [
      "here-document-dollars",
      `cat <<EOF\n${"$x".repeat(bodyParameterCount)}\nEOF\nafter\n`,
    ],
  ];
  for (const [name, contents] of largeValidSources) {
    await context.test(name, () => {
      assertValid(writeSource(name, contents), name, completionOnly);
    });
  }

  await context.test("queued here-documents", () => {
    const manyDocuments = writeSource(
      "many-documents",
      `cat${" <<X".repeat(pendingDocumentCount)}\n${"body\nX\n".repeat(pendingDocumentCount)}after\n`,
    );
    assertRepeatedColdParse(
      "resource",
      manyDocuments,
      "many-documents",
      completionOnly,
    );
  });

  function nestedDocuments(depth) {
    let contents = "cat <<D0\n";
    for (let counter = 1; counter < depth; counter += 1) {
      contents += `$(cat <<D${counter}\n`;
    }
    contents += "leaf\n";
    for (let counter = depth - 1; counter >= 0; counter -= 1) {
      contents += `D${counter}\n`;
      if (counter > 0) {
        contents += ")\n";
      }
    }
    return `${contents}after\n`;
  }

  await context.test("nested here-documents at capacity", () => {
    const deepDocuments = writeSource(
      "deep-documents",
      nestedDocuments(maximumNestedDocuments),
    );
    assertValid(deepDocuments, "deep-documents", completionOnly);
  });

  await context.test("nested here-documents above capacity", () => {
    const excessDepth = writeSource(
      "excess-document-depth",
      nestedDocuments(maximumNestedDocuments + 1),
    );
    assert.equal(
      runParse({
        ...completionOnly,
        source: excessDepth,
        mode: "resource",
        description: "nested document metadata exceeds 1024 bytes",
      }).status,
      1,
    );
    assertRepeatedColdParse(
      "resource",
      excessDepth,
      "excess-document-depth",
      completionOnly,
    );
  });

  await context.test("deep here-documents complete deterministically", () => {
    const boundedDocuments = writeSource(
      "deep-documents-bounded",
      nestedDocuments(excessDocumentDepth),
    );
    assertRepeatedColdParse(
      "resource",
      boundedDocuments,
      "deep-documents-bounded",
      completionOnly,
    );
  });

  const overlongDelimiter = "D".repeat(1024);
  for (const [name, prefix] of [
    [
      "delimiter capacity",
      `cat <<${overlongDelimiter}\nbody\n${overlongDelimiter}\n`,
    ],
    ["nested document capacity", nestedDocuments(maximumNestedDocuments + 1)],
  ]) {
    await context.test(
      `${name} can be repaired without losing following source`,
      () => {
        const suffix = `printf '終😀' "\${x:-値}"\n`;
        const initial = writeSource(name, prefix + suffix);
        const final = writeSource(`${name}-repaired`, `:\n${suffix}`);
        assertIncrementalEqualsFresh(initial, final, name, {
          byte: 0,
          deleteBytes: Buffer.byteLength(prefix),
          insert: ":\n",
        });
      },
    );
  }

  await context.test("nested backquotes", () => {
    let nestedBackquotes = "echo `level1 ";
    for (let level = 2; level <= backquoteDepth; level += 1) {
      nestedBackquotes += `${"\\".repeat(2 ** (level - 1) - 1)}\`level${level} `;
    }
    nestedBackquotes += "leaf";
    for (let level = backquoteDepth; level >= 2; level -= 1) {
      nestedBackquotes += `${"\\".repeat(2 ** (level - 1) - 1)}\` end${level}`;
    }
    nestedBackquotes += "`\n";
    assertValid(
      writeSource("nested-backquotes", nestedBackquotes),
      "nested-backquotes",
      completionOnly,
    );
  });
});

const scalingInputMultipliers = [1, 2, 4];

for (const { name, units, source } of scalingWorkloads()) {
  for (const factor of scalingInputMultipliers) {
    test(`sh: ${name} parses through EOF at scale ${factor}`, () => {
      assertValid(
        writeSource(`${name}-${factor}`, source(units * factor)),
        name,
      );
    });
  }
}
