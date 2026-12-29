import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { basename, join } from "node:path";
import { after, before } from "node:test";
import Parser from "tree-sitter";
import { buildParser, createTreeSitter } from "../../scripts/tree-sitter.js";
import {
  assertCstOutputsEqual,
  assertCstSourceContract,
  assertFreshOutputsEqual,
  hasRecovery,
  parseCst,
  rootEndPoint,
  sourcePoint,
} from "./cst.js";

export function createParser(language) {
  const parser = new Parser();
  parser.setLanguage(language);
  return parser;
}

export function applyEdits(source, edits) {
  let bytes = Buffer.from(source);
  for (const edit of edits) {
    const { byte, deleteBytes, insert } = edit;
    const description = JSON.stringify(edit);
    assert.ok(
      Number.isSafeInteger(byte) && byte >= 0,
      `invalid byte offset: ${description}`,
    );
    assert.ok(
      Number.isSafeInteger(deleteBytes) && deleteBytes >= 0,
      `invalid deletion length: ${description}`,
    );
    assert.equal(typeof insert, "string", `invalid insertion: ${description}`);
    assert.ok(
      byte <= bytes.length && deleteBytes <= bytes.length - byte,
      `edit exceeds ${bytes.length} source bytes: ${description}`,
    );
    bytes = Buffer.concat([
      bytes.subarray(0, byte),
      Buffer.from(insert),
      bytes.subarray(byte + deleteBytes),
    ]);
  }
  return bytes;
}

function formatEdit({ byte, deleteBytes, insert }) {
  return `${byte} ${deleteBytes} ${insert}`;
}

let runner;
let library;
let contractsQuery;

before(() => {
  runner = createTreeSitter();
  library = buildParser(runner);
  contractsQuery = join(runner.directory, "contracts.scm");
  writeFileSync(
    contractsQuery,
    "(line_continuation) @line.continuation\n\n(function_definition\n  name: (fname) @function)\n",
  );
});
after(() => runner?.close());

const commandTimeoutMs = 60_000;

function runParserCommand(args, options = {}) {
  const result = runner.run(args, {
    timeout: commandTimeoutMs,
    ...options,
  });
  assert.ifError(result.error);
  assert.equal(result.signal, null);
  assert.ok(
    result.status === 0 || result.status === 1,
    (result.stdout ?? "") + result.stderr,
  );
  return result;
}

export function lines(...sourceLines) {
  return `${sourceLines.join("\n")}\n`;
}

let sourceSequence = 0;

export function writeSource(name, contents) {
  sourceSequence += 1;
  const sourcePath = join(
    runner.directory,
    `${sourceSequence}-${name.replace(/[^A-Za-z0-9_.-]/g, "-")}.sh`,
  );
  writeFileSync(sourcePath, contents);
  return sourcePath;
}

const parseTimeoutMicros = 10_000_000;

export function runParse(options) {
  const {
    source,
    description = basename(source),
    edits = [],
    mode = "valid",
    expectedSource = source,
    debug = false,
    format = "cst",
    timeoutMicros = parseTimeoutMicros,
    completionOnly = false,
    processTimeoutMs = commandTimeoutMs,
  } = options;
  const args = ["parse", "--lib-path", library, "--lang-name", "sh"];
  if (debug) args.push("-d");
  if (format === "cst") args.push("--cst");
  else if (format === "summary") args.push("--quiet", "--json-summary");
  else
    assert.equal(format, "tree", `${description}: unknown parse output format`);
  if (!completionOnly) args.push("--timeout", String(timeoutMicros));
  if (edits.length > 0) args.push("--edits", ...edits.map(formatEdit));
  args.push("--", source);
  const result = runParserCommand(args, { timeout: processTimeoutMs });
  const output = result.stdout;
  assert.ok(
    output.length > 0,
    `${description}: parser produced no ${format} output`,
  );
  const isCst = format === "cst";
  const rootType = isCst ? parseCst(output)[0]?.content : undefined;
  const recovery = isCst && hasRecovery(output);

  if (mode === "valid") {
    assert.equal(
      result.status,
      0,
      `${description}: expected a valid parse\n${output}`,
    );
    if (format === "tree")
      assert.doesNotMatch(output, /\((ERROR|MISSING)[ \t]/);
    else if (format === "summary")
      assert.equal(
        JSON.parse(output).parse_summaries[0].successful,
        true,
        output,
      );
    else {
      assert.equal(
        rootType,
        "program",
        `${description}: missing program root\n${output}`,
      );
      assert.equal(
        recovery,
        false,
        `${description}: unexpected recovery\n${output}`,
      );
    }
  } else if (mode === "resource") {
    assert.equal(
      format,
      "cst",
      `${description}: resource checks require CST output`,
    );
    assert.ok(
      rootType === "program" || rootType === "ERROR",
      `${description}: resource-bounded parse has no program or ERROR root\n${output}`,
    );
  } else {
    assert.equal(mode, "recovery", `${description}: unknown parse mode`);
  }

  const expectedBytes = readFileSync(expectedSource);
  const expectedEnd = sourcePoint(expectedBytes, expectedBytes.length);
  const actualEnd = rootEndPoint(format, output);
  assert.notEqual(
    actualEnd,
    undefined,
    `${description}: parser root range is unreadable`,
  );
  assert.equal(
    actualEnd,
    expectedEnd,
    `${description}: parser stopped at ${actualEnd} before source EOF ${expectedEnd}`,
  );
  if (isCst && mode === "valid") assertCstSourceContract(output, expectedBytes);
  return {
    debugOutput: result.stderr,
    output,
    status: result.status,
    recovery,
  };
}

export function runQuery(source, queryPath = contractsQuery) {
  const result = runParserCommand([
    "query",
    "--lib-path",
    library,
    "--lang-name",
    "sh",
    "--captures",
    queryPath,
    "--",
    source,
  ]);
  assert.equal(result.status, 0, result.stdout + result.stderr);
  return result.stdout;
}

export function assertValid(
  source,
  description = basename(source),
  options = {},
) {
  return runParse({ ...options, description, format: "summary", source });
}

export function parseRecovery(source, description = basename(source)) {
  return runParse({ description, format: "tree", mode: "recovery", source })
    .output;
}

export function parseValidCst(source, description = basename(source)) {
  return runParse({ description, source }).output;
}

export function assertRepeatedColdParse(mode, source, name, options = {}) {
  const first = runParse({
    description: `${name} first cold parse`,
    mode,
    source,
    ...options,
  });
  const second = runParse({
    description: `${name} second cold parse`,
    mode,
    source,
    ...options,
  });
  assertFreshOutputsEqual(name, first, second);
}

function assertEditHistory(initialSource, finalSource, name, edits) {
  assert.ok(
    edits.length > 0,
    `${name}: incremental parse requires an edit history`,
  );
  assert.ok(
    applyEdits(readFileSync(initialSource), edits).equals(
      readFileSync(finalSource),
    ),
    `${name}: edit sequence does not produce the final source`,
  );
}

export function compareIncrementalAndFresh(
  { debug = false, mode = "valid" },
  initialSource,
  finalSource,
  name,
  ...edits
) {
  assertEditHistory(initialSource, finalSource, name, edits);
  const incremental = runParse({
    debug,
    description: `${name} incremental`,
    edits,
    expectedSource: finalSource,
    mode,
    source: initialSource,
  });
  const fresh = runParse({
    description: `${name} fresh`,
    mode,
    source: finalSource,
  });
  if (fresh.status === 0 && !fresh.recovery) {
    assertCstOutputsEqual(
      `${name} incremental and fresh parses`,
      incremental,
      fresh,
    );
  }
  return [incremental, fresh];
}

export function assertIncrementalEqualsFresh(
  initialSource,
  finalSource,
  name,
  ...edits
) {
  return compareIncrementalAndFresh(
    {},
    initialSource,
    finalSource,
    name,
    ...edits,
  ).map(({ output }) => output);
}

export function parseRecoveryAfterEdits(
  initialSource,
  finalSource,
  name,
  ...edits
) {
  return compareIncrementalAndFresh(
    { mode: "recovery" },
    initialSource,
    finalSource,
    name,
    ...edits,
  ).map(({ output }) => output);
}
