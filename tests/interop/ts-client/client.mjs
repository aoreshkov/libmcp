// SPDX-License-Identifier: Apache-2.0
// Interop test: the TypeScript SDK client (modern era, pinned to 2026-07-28)
// against libkamak's hello_stdio_server over stdio.
//   node client.mjs <path-to-hello_stdio_server>
import assert from 'node:assert/strict';
import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

const serverPath = process.argv[2];
if (!serverPath) {
  console.error('usage: node client.mjs <server-executable>');
  process.exit(2);
}

const client = new Client(
  { name: 'libkamak-interop', version: '1.0.0' },
  {
    capabilities: { elicitation: {} },
    versionNegotiation: { mode: { pin: '2026-07-28' } },
  },
);
let elicitations = 0;
client.setRequestHandler('elicitation/create', async () => {
  elicitations++;
  return { action: 'accept', content: { ok: true } };
});

const checks = [];
async function check(name, fn) {
  try {
    await fn();
    checks.push([name, true]);
  } catch (err) {
    checks.push([name, false, err]);
  }
}

await client.connect(new StdioClientTransport({ command: serverPath, args: [] }));

await check('tools/list', async () => {
  const { tools } = await client.listTools();
  assert.deepEqual(tools.map((t) => t.name), ['echo', 'add', 'book_flight', 'slow']);
});
await check('tools/call text', async () => {
  const r = await client.callTool({ name: 'echo', arguments: { text: 'hi' } });
  assert.deepEqual(r.content, [{ type: 'text', text: 'hi' }]);
});
await check('tools/call structured', async () => {
  const r = await client.callTool({ name: 'add', arguments: { a: 2, b: 40 } });
  assert.deepEqual(r.structuredContent, { sum: 42 });
});
await check('tools/call tool error', async () => {
  const r = await client.callTool({ name: 'echo', arguments: {} });
  assert.equal(r.isError, true);
});
await check('tools/call unknown tool', async () => {
  await assert.rejects(client.callTool({ name: 'nope', arguments: {} }));
});
await check('multi round-trip elicitation', async () => {
  const r = await client.callTool({ name: 'book_flight', arguments: {} });
  assert.equal(elicitations, 1);
  assert.deepEqual(r.content, [{ type: 'text', text: 'Booked (quote:EUR 120).' }]);
});
await check('progress', async () => {
  const seen = [];
  const r = await client.callTool({ name: 'slow', arguments: {} }, { onprogress: (p) => seen.push(p.progress) });
  assert.deepEqual(r.content, [{ type: 'text', text: 'done' }]);
  assert.deepEqual(seen, [1, 2, 3]);
});
await check('resources/list + templates', async () => {
  const { resources } = await client.listResources();
  assert.equal(resources[0].uri, 'info://server');
  const { resourceTemplates } = await client.listResourceTemplates();
  assert.equal(resourceTemplates[0].uriTemplate, 'greeting://{name}');
});
await check('resources/read template', async () => {
  const r = await client.readResource({ uri: 'greeting://Ada%20Lovelace' });
  assert.equal(r.contents[0].text, 'Hello, Ada Lovelace!');
});
await check('prompts/get', async () => {
  const r = await client.getPrompt({ name: 'greet', arguments: { name: 'Ada' } });
  assert.equal(r.messages[0].role, 'user');
  assert.match(r.messages[0].content.text, /Ada/);
});
await check('completion/complete', async () => {
  const r = await client.complete({
    ref: { type: 'ref/prompt', name: 'greet' },
    argument: { name: 'name', value: 'A' },
  });
  assert.deepEqual(r.completion.values, ['Ada', 'Alan']);
});

await client.close();

let failed = 0;
for (const [name, ok, err] of checks) {
  console.log(`${ok ? 'ok  ' : 'FAIL'} ${name}${ok ? '' : `: ${err?.message ?? err}`}`);
  if (!ok) failed++;
}
console.log(`${checks.length - failed}/${checks.length} interop checks passed`);
process.exit(failed === 0 ? 0 : 1);
