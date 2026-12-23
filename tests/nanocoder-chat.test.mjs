// node --test tests/nanocoder-chat.test.mjs
import { strict as assert } from 'node:assert';
import test from 'node:test';
import { project } from '../tools/nanocoder-chat.mjs';

const rows = messages => project({ messages }).trimEnd().split('\n').map(JSON.parse);

test('only conversational text and tool state cross the projection', () => {
  const visible = rows([
    { role: 'system', content: 'internal' },
    { role: 'user', content: 'Bash command output: internal' },
    { role: 'user', content: '<nanocoder-internal-walkthrough>internal' },
    { role: 'user', content: 'approved <approved_plan>internal' },
    { role: 'user', content: 'Read\nthis', images: ['internal'] },
    { role: 'assistant', content: '', reasoning: 'internal',
      tool_calls: [{ id: 'A', function: { name: 'read_file', arguments: { path: 'internal' } } }] },
    { role: 'tool', tool_call_id: 'A', content: 'internal', structuredContent: { text: 'internal' } },
    { role: 'assistant', content: 'Done', reasoning: 'internal' },
    { role: 'assistant', displayOnly: true, content: 'internal' },
  ]);
  assert.deepEqual(visible, [
    { role: 'meta', truncated: false },
    { role: 'user', text: 'Read\nthis' },
    { role: 'call', id: 'A', name: 'read_file' },
    { role: 'tool', id: 'A', failed: false },
    { role: 'assistant', text: 'Done' },
  ]);
});

test('a new window keeps recent messages even after oversized and malformed turns', () => {
  const messages = Array.from({ length: 1200 }, (_, i) => ({ role: 'user', content: String(i) }));
  messages.push(null, { role: 'user', content: {} }, { role: 'assistant', content: '😀'.repeat(8000) },
    { role: 'assistant', content: 'Latest' });
  const visible = rows(messages);
  assert.equal(visible.length, 481);
  assert.ok(visible[0].truncated);
  assert.equal(visible.at(-1).text, 'Latest');
  assert.ok(visible.at(-2).text.endsWith('[… truncated]'));
  assert.ok(Buffer.byteLength(project({messages: Array(100).fill(messages.at(-2))})) < 500 * 1024);
  assert.deepEqual(rows([]), [{ role: 'meta', truncated: false }]);
});

test('clipping inside a surrogate pair still produces valid Unicode for the Rust parser', () => {
  const id = 'x'.repeat(179) + '😀';
  const visible = rows([
    { role: 'assistant', content: 'x'.repeat(13999) + '😀', tool_calls: [{ id, function: { name: id } }] },
    { role: 'tool', tool_call_id: id },
    { role: 'user', content: '\uDC00' },
  ]);
  assert.equal(visible.length, 5);
  for (const entry of visible) {
    for (const field of ['text', 'id', 'name']) {
      if (field in entry) assert.ok(entry[field].isWellFormed());
    }
  }
  assert.equal(visible[2].id, visible[3].id);
});
