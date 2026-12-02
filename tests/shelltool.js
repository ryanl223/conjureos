// Drives bash the way a coding agent's shell tool does: a command at a time,
// each in a process group of its own, its output collected through pipes,
// a time limit, and the whole group killed when the limit passes.
//
// It prints a line a test, then "SHELLTOOL n passed, m failed". On ConjureOS:
//
//   node /usr/share/conjure/tests/shelltool.js                    with Node in the image
//   BUN_BE_BUN=1 claude /usr/share/conjure/tests/shelltool.js     with Claude Code in it, whose runtime is Bun
const { spawn, execFile, spawnSync } = require('child_process');
const fs = require('fs'), net = require('net'), os = require('os'), path = require('path');

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'shelltool-'));
let passed = 0, failed = 0;

function run(command, { timeout = 15000, input = null, grace = 1000, cwd = dir, env = process.env, signal = 'SIGTERM' } = {}) {
  return new Promise(resolve => {
    const started = Date.now();
    const child = spawn('bash', ['-c', command], { detached: true, stdio: ['pipe', 'pipe', 'pipe'], cwd, env });
    let stdout = '', stderr = '', timedOut = false, killer = null;
    child.stdout.on('data', d => { stdout += d; });
    child.stderr.on('data', d => { stderr += d; });
    child.stdin.on('error', () => {});
    if (input !== null) child.stdin.write(input);
    child.stdin.end();
    const timer = setTimeout(() => {
      timedOut = true;
      try { process.kill(-child.pid, signal); } catch (e) {}
      killer = setTimeout(() => { try { process.kill(-child.pid, 'SIGKILL'); } catch (e) {} }, grace);
    }, timeout);
    child.on('error', error => { clearTimeout(timer); clearTimeout(killer); resolve({ error, stdout, stderr, ms: Date.now() - started }); });
    child.on('close', (code, sig) => { clearTimeout(timer); clearTimeout(killer); resolve({ code, signal: sig, stdout, stderr, timedOut, pid: child.pid, ms: Date.now() - started }); });
  });
}

async function check(name, body) {
  const started = Date.now();
  let why = null;
  try { why = await Promise.race([body(), new Promise(r => setTimeout(() => r('the test itself hung'), 40000))]); } catch (e) { why = 'threw ' + (e && e.stack || e); }
  if (why) { failed++; console.log('FAIL ' + name + ': ' + String(why).slice(0, 300).replace(/\n/g, ' | ')); }
  else { passed++; console.log('ok   ' + name + ' (' + (Date.now() - started) + ' ms)'); }
}
const want = (r, fields) => { for (const k in fields) if (r[k] !== fields[k]) return k + ': wanted ' + JSON.stringify(fields[k]) + ', got ' + JSON.stringify(r[k]) + ' (stderr: ' + (r.stderr || '').slice(0, 120) + ')'; return null; };
const sleep = ms => new Promise(r => setTimeout(r, ms));

(async () => {
  await check('output and exit status', async () => want(await run('echo hello; exit 3'), { stdout: 'hello\n', code: 3 }));
  await check('stderr apart from stdout', async () => want(await run('echo out; echo err >&2'), { stdout: 'out\n', stderr: 'err\n', code: 0 }));
  await check('two megabytes through a pipe', async () => { const r = await run("head -c 2000000 /dev/zero | tr '\\0' x"); return r.stdout.length === 2000000 ? null : 'got ' + r.stdout.length + ' bytes'; });
  await check('standard input', async () => want(await run('cat; echo end', { input: 'typed\n' }), { stdout: 'typed\nend\n', code: 0 }));
  await check('standard input is not a terminal', async () => want(await run('test -t 0 || echo no; test -t 1 || echo no; tty'), { stdout: 'no\nno\nnot a tty\n' }));
  await check('environment and directory', async () => want(await run('echo $AGENT_VAR; pwd -P', { env: { ...process.env, AGENT_VAR: 'set' } }), { stdout: 'set\n' + fs.realpathSync(dir) + '\n' }));
  await check('pipeline with the usual tools', async () => want(await run("printf 'b 2\\na 1\\nc 3\\n' | sort | awk '{s+=$2} END {print s}' | sed 's/^/sum=/'"), { stdout: 'sum=6\n', code: 0 }));
  await check('pipefail', async () => want(await run('set -o pipefail; false | cat'), { code: 1 }));
  await check('here document, substitution, process substitution', async () => want(await run('cat > f.txt <<EOF\nline $((6*7))\nEOF\ndiff <(cat f.txt) f.txt && echo same-$(wc -l < f.txt)'), { stdout: 'same-1\n', code: 0 }));
  await check('files written are there to read', async () => { await run('mkdir -p a/b && echo data > a/b/c.txt'); return fs.readFileSync(path.join(dir, 'a/b/c.txt'), 'utf8') === 'data\n' ? null : 'not as written'; });
  await check('text beyond ASCII', async () => want(await run("printf 'h\\303\\251llo \\342\\234\\223\\n' | cat"), { stdout: 'héllo ✓\n' }));
  await check('exit trap', async () => want(await run("trap 'echo bye' EXIT; echo hi"), { stdout: 'hi\nbye\n' }));
  await check('background jobs and wait', async () => want(await run('sleep 0.3 & sleep 0.2 & wait; echo done'), { stdout: 'done\n', code: 0 }));
  await check('a broken pipe ends the writer', async () => { const r = await run('yes | head -1; echo status=${PIPESTATUS[0]}'); return r.stdout === 'y\nstatus=141\n' ? null : JSON.stringify(r.stdout); });
  await check('find piped to head', async () => { const r = await run("find /usr -name '*.so*' 2>/dev/null | head -3 | wc -l"); return r.stdout.trim() === '3' ? null : JSON.stringify(r); });
  await check('time limit ends a command', async () => { const r = await run('sleep 30', { timeout: 800 }); return r.timedOut && r.signal === 'SIGTERM' && r.ms < 4000 ? null : JSON.stringify(r); });
  await check('time limit ends the whole tree', async () => {
    const r = await run('sleep 31 & sleep 32 & (sleep 33; echo late) & wait', { timeout: 800 });
    await sleep(300);
    const left = (await run('pgrep -x sleep | wc -l')).stdout.trim();
    return r.timedOut && left === '0' ? null : 'left ' + left + ' sleeps; ' + JSON.stringify(r);
  });
  await check('a command deaf to SIGTERM is killed', async () => { const r = await run("trap '' TERM; sleep 30", { timeout: 500, grace: 700 }); return r.timedOut && r.signal === 'SIGKILL' && r.ms < 5000 ? null : JSON.stringify(r); });
  await check('interrupting a command', async () => { const r = await run('sleep 30', { timeout: 500, signal: 'SIGINT' }); return r.signal === 'SIGINT' || r.code === 130 ? null : JSON.stringify(r); });
  await check('a job left in the background does not hold the command', async () => { const r = await run('sleep 3 > /dev/null 2>&1 & echo started'); return r.stdout === 'started\n' && r.ms < 2000 ? null : JSON.stringify(r); });
  await check('reading the terminal from a detached command fails at once', async () => { const r = await run('cat /dev/tty; echo status=$?', { timeout: 4000 }); return !r.timedOut && /status=[1-9]/.test(r.stdout) ? null : JSON.stringify(r); });
  await check('eight commands at once', async () => { const rs = await Promise.all([...Array(8)].map((_, i) => run('sleep 0.2; echo ' + i))); return rs.every((r, i) => r.stdout === i + '\n') ? null : JSON.stringify(rs.map(r => r.stdout)); });
  await check('sixty commands in a row', async () => { const t = Date.now(); for (let i = 0; i < 60; i++) { const r = await run('echo ' + i); if (r.stdout !== i + '\n') return 'command ' + i + ': ' + JSON.stringify(r); } console.log('     (' + Math.round((Date.now() - t) / 60) + ' ms each)'); return null; });
  await check('a program run without a shell', () => new Promise(r => execFile('ls', ['-a', dir], (e, out) => r(e ? String(e) : out.includes('f.txt') ? null : out))));
  await check('a program run and waited for in one call', async () => { const r = spawnSync('sh', ['-c', 'echo sync; exit 4']); return r.status === 4 && String(r.stdout) === 'sync\n' ? null : JSON.stringify(r); });
  await check('ps and kill see the processes', async () => { const r = await run('sleep 20 & p=$!; ps -o comm= -p $p; kill $p; wait $p; echo $?'); return r.stdout === 'sleep\n143\n' ? null : JSON.stringify(r); });
  await check('timeout', async () => want(await run('timeout 0.5 sleep 5; echo $?'), { stdout: '124\n' }));
  await check('a named pipe', async () => want(await run('mkfifo p && (echo through > p &) && cat p'), { stdout: 'through\n' }));
  await check('python starting programs', async () => want(await run("python3 -c \"import subprocess; print(subprocess.run(['sh','-c','echo inner; exit 2'], capture_output=True).stdout.decode().strip())\""), { stdout: 'inner\n' }));
  await check('git: a repository, a commit, a diff', async () => {
    if ((await run('command -v git')).code !== 0) { console.log('     (no git in this image: skipped)'); return null; }
    const r = await run('git init -q r && cd r && echo one > f && git add f && git -c user.name=T -c user.email=t@example.org commit -qm first && echo two >> f && git diff --stat | tail -1 && git status --short');
    return /1 file changed/.test(r.stdout) && / M f/.test(r.stdout) ? null : JSON.stringify(r);
  });
  await check('a socket with a name in the filesystem', () => new Promise(resolve => {
    const name = path.join(dir, 'sock');
    const server = net.createServer(c => { c.on('data', d => c.end('echo:' + d)); });
    server.on('error', e => resolve('server: ' + e));
    server.listen(name, () => {
      const c = net.connect(name);
      let got = '';
      c.on('error', e => resolve('client: ' + e));
      c.on('data', d => { got += d; });
      c.on('end', () => { server.close(); resolve(got === 'echo:ping' ? null : JSON.stringify(got)); });
      c.write('ping');
    });
  }));
  await check('nothing left running', async () => { await sleep(3200); const r = await run("ps -e -o args= | grep -E '^sleep (20|3[0-3])" + String.fromCharCode(36) + "' | tr '\\n' ';'"); return r.stdout ? 'still there: ' + r.stdout : null; });
  fs.rmSync(dir, { recursive: true, force: true });
  console.log('SHELLTOOL ' + passed + ' passed, ' + failed + ' failed');
})();
