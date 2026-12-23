// Loaded with node --import by the opt-in launcher. Read the same ES modules
// as the CLI. Never derive a saved UUID from a hook, argv, cwd, or file age.
import { constants, lstatSync, mkdirSync, readFileSync, realpathSync, renameSync, unlinkSync, writeFileSync } from 'node:fs';
import { lstat, open, readdir, readFile, unlink } from 'node:fs/promises';
import { dirname, isAbsolute, join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { isMainThread } from 'node:worker_threads';

const uuid = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/;
const maxFileBytes = 16 * 1024 * 1024;
const maxWindowBytes = 480 * 1024;

// A small allowlist. In particular never copy reasoning, tool arguments or
// results, images, system messages, or Nanocoder's internal plan prompts.
export function project(session) {
  const rows = [];
  let bytes = 0, truncated = false;
  function add(row) {
    const line = JSON.stringify(row) + '\n';
    bytes += Buffer.byteLength(line);
    if (bytes > maxWindowBytes || rows.length >= 480) {
      truncated = true;
      return;
    }
    rows.push(line);
  }
  for (let i = session.messages.length - 1; i >= 0 && !truncated; --i) {
    const message = session.messages[i];
    if (!message || message.displayOnly) continue;
    const { role, content, tool_calls } = message;
    if (role === 'tool' && typeof message.tool_call_id === 'string') {
      add({ role, id: message.tool_call_id.slice(0, 180).toWellFormed(), failed: message.isError === true });
      continue;
    }
    if (role !== 'user' && role !== 'assistant') continue;
    if (role === 'assistant' && Array.isArray(tool_calls)) {
      for (let j = tool_calls.length - 1; j >= 0 && !truncated; --j) {
        const call = tool_calls[j];
        const name = call?.function?.name;
        if (typeof call?.id === 'string' && typeof name === 'string') {
          add({ role: 'call', id: call.id.slice(0, 180).toWellFormed(), name: name.slice(0, 180).toWellFormed() });
        }
      }
    }
    if (typeof content !== 'string' || !content.trim() || truncated) continue;
    if (role === 'user' && (content.startsWith('<nanocoder-internal-walkthrough>') ||
        content.startsWith('Bash command output:') || content.includes('<approved_plan>') ||
        content.trim() === 'The plan above is approved. Proceed with implementing it now.')) continue;
    const text = content.length <= 14000 ? content : content.slice(0, 14000) + '\n[… truncated]';
    add({ role, text: text.toWellFormed() });
  }
  return JSON.stringify({ role: 'meta', truncated }) + '\n' + rows.reverse().join('');
}

function privateDirectory(path) {
  const stat = lstatSync(path);
  return stat.isDirectory() && stat.uid === process.getuid() && !(stat.mode & 0o077);
}

function startTicks(stat) {
  return stat.slice(stat.lastIndexOf(')') + 1).trim().split(/\s+/)[19];
}

// A forced termination cannot run the normal exit handler. Prune only
// adapter-owned filenames whose exact Linux process no longer exists.
async function sweep(root) {
  for (const name of await readdir(root)) {
    const match = /^([1-9]\d*)-([1-9]\d*)\.jsonl(?:\.tmp)?$/.exec(name);
    if (!match) continue;
    try {
      const stat = await readFile(`/proc/${match[1]}/stat`, 'utf8');
      if (startTicks(stat) === match[2]) continue;
    } catch (error) {
      if (error.code !== 'ENOENT') continue;
    }
    await unlink(join(root, name)).catch(() => {});
  }
}

async function observe() {
  if (!isMainThread || !process.stdin.isTTY || !process.env.SIDE2_SESSION_ID ||
      !process.env.SIDE2_SOCKET || process.env.SIDE2_NANOCODER_CHAT === '0') return;
  const cli = realpathSync(process.argv[1]);
  if (!cli.endsWith('/@nanocollective/nanocoder/dist/cli.js')) return;
  const moduleURL = name => pathToFileURL(join(dirname(cli), 'session', name)).href;
  const { getCliSessionId } = await import(moduleURL('cli-session-context.js'));
  if (typeof getCliSessionId !== 'function') return;
  const runtime = process.env.XDG_RUNTIME_DIR;
  if (!runtime || !isAbsolute(runtime) || !privateDirectory(runtime)) return;
  const root = join(runtime, 'side2-nanocoder');
  mkdirSync(root, { recursive: true, mode: 0o700 });
  if (!privateDirectory(root)) return;
  const ticks = startTicks(readFileSync('/proc/self/stat', 'utf8'));
  void sweep(root).catch(() => {});
  if (!/^\d+$/.test(ticks)) return;
  const out = join(root, `${process.pid}-${ticks}.jsonl`);
  const temp = out + '.tmp';
  const clean = path => { try { unlinkSync(path); } catch {} };
  process.once('exit', () => { clean(out); clean(temp); });
  let previous, previousId, fingerprint, manager;
  function publish(id, text) {
    if (previous === text) {
      previousId = id;
      return;
    }
    // An atomic replacement makes the existing transcript watcher start a
    // new epoch, including when /clear leaves no messages.
    try {
      writeFileSync(temp, text, { mode: 0o600, flag: 'wx' });
      renameSync(temp, out);
      previous = text;
      previousId = id;
    } finally {
      clean(temp);
    }
  }
  const empty = '{"role":"meta"}\n';
  publish(null, empty);
  async function update() {
    const id = getCliSessionId();
    if (id !== previousId) {
      publish(id, empty);
      fingerprint = undefined;
    }
    if (typeof id !== 'string' || !uuid.test(id)) return;
    // Only consult the CLI's initialized singleton. Never initialize, repair
    // or clean its store. This also respects non-default sessions.directory.
    manager ??= (await import(moduleURL('session-manager.js'))).sessionManager;
    if (!manager?.initialized || !manager.sessionsDir) return;
    const path = join(manager.sessionsDir, id + '.json');
    const info = await lstat(path, { bigint: true });
    const key = `${info.dev}:${info.ino}:${info.mtimeNs}:${info.size}`;
    if (key === fingerprint) return;
    if (!info.isFile() || info.size > maxFileBytes) throw new Error();
    const file = await open(path, constants.O_RDONLY | constants.O_NOFOLLOW | constants.O_NONBLOCK);
    try {
      const stat = await file.stat();
      if (!stat.isFile() || stat.uid !== process.getuid() || stat.size > maxFileBytes) throw new Error();
      const data = Buffer.alloc(stat.size);
      const { bytesRead } = await file.read(data, 0, stat.size, 0);
      if (bytesRead !== data.length || id !== getCliSessionId()) return;
      const session = JSON.parse(data.toString('utf8'));
      if (session.id !== id || !Array.isArray(session.messages)) throw new Error();
      publish(id, project(session));
      fingerprint = key;
    } finally {
      await file.close();
    }
  }
  async function tick() {
    try {
      await update();
    } catch {
      fingerprint = undefined;
      try { publish(null, empty); } catch {}
    }
    setTimeout(tick, 500).unref();
  }
  setTimeout(tick, 500).unref();
}

// The observer must never keep the CLI alive or turn a missing feature into
// a startup failure on a different Nanocoder release.
await observe().catch(() => {});
