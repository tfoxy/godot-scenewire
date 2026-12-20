#!/usr/bin/env -S pnpm exec tsx --conditions=development
import { spawnSync } from "node:child_process";
import { readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
// Pure Windows live-harness guards. No browser launch or download. Child imports simulate each
// OS so the Windows resolver can be checked on Linux, without accessing Playwright's cache.
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const harness = fileURLToPath(
  new URL("../lib/browser-harness.ts", import.meta.url),
);
const root = makeSelfTestTempDir(join(tmpdir(), "wlive-guards-"));
let passed = 0;
let failed = 0;
const check = (name: string, ok: boolean) => {
  if (ok) passed++;
  else failed++;
  console.log(`${ok ? "PASS" : "FAIL"} ${name}`);
};
const child = (platform: string, executable?: string) => {
  const env = { ...process.env };
  delete env.RS_PINNED_CHROMIUM_EXE;
  if (executable !== undefined) env.RS_PINNED_CHROMIUM_EXE = executable;
  return spawnSync(
    process.execPath,
    [
      ...process.execArgv,
      "--input-type=module",
      "-e",
      `Object.defineProperty(process, 'platform', { value: ${JSON.stringify(platform)} });
     const h = await import(${JSON.stringify(harness)});
     console.log(JSON.stringify(h.resolvePinnedChromium()));`,
    ],
    { encoding: "utf8", env },
  );
};
try {
  const linux = child("linux", "/untrusted/chrome.exe");
  check(
    "refuses Windows executable override at module load on Linux",
    linux.status !== 0 &&
      linux.stderr.includes("RS_PINNED_CHROMIUM_EXE is Windows-only"),
  );
  const absent = child("win32");
  check(
    "Windows requires explicit pinned executable",
    absent.status !== 0 &&
      absent.stderr.includes("Windows requires RS_PINNED_CHROMIUM_EXE"),
  );
  const fake = join(root, "chrome.exe");
  writeFileSync(fake, "untrusted executable");
  const mismatch = child("win32", fake);
  const { createHash } = await import("node:crypto");
  const digest = createHash("sha256").update(readFileSync(fake)).digest("hex");
  const fetcher = readFileSync(
    new URL("../fetch-cft-windows.py", import.meta.url),
    "utf8",
  );
  const expected = /EXPECTED_EXE_SHA256 = "([a-f0-9]{64})"/.exec(fetcher)?.[1];
  check(
    "Windows digest mismatch names actual and pinned sha256 before cache resolution",
    !!expected &&
      mismatch.status !== 0 &&
      mismatch.stderr.includes(digest) &&
      mismatch.stderr.includes(expected),
  );
  const judge = spawnSync(
    "python3",
    [
      "-I",
      "-c",
      `
import contextlib, errno, hashlib, importlib.util, io, json, os, shutil, stat, subprocess, sys
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock, Mock, patch
spec = importlib.util.spec_from_file_location('driver', sys.argv[1])
driver = importlib.util.module_from_spec(spec)
spec.loader.exec_module(driver)
root = Path(sys.argv[2]) / 'judge'

def put(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value), encoding='utf-8')

def fixture(leg):
    if root.exists(): shutil.rmtree(root)
    for invocation in (['default', 'late'] if leg == 'carriers' else ['wss']):
        run = root / invocation
        names = {'default': ['ws', 'auto', 'auto-wrong-hash', 'auto-no-wt'], 'late': ['ws', 'ws-late'], 'wss': ['wss']}[invocation]
        ids = ['streams-ended', 'recording-equals-tap', 'page-is-package-only'] + {'default': ['sabotage-wrong-hash', 'sabotage-wrong-token', 'auto-fallbacks', 'ws-wt-same-pixels'], 'late': ['late-join'], 'wss': ['wss-tls']}[invocation]
        put(run / 'page/client-carrier.json', {'legs': {name: {'ended': True, 'applied': 2} for name in names}, 'checks': [{'id': name, 'passed': True} for name in ids]})
        (run / 'page/exit-code.txt').write_text('0')
        put(run / 'host.json', {'listened': True, 'exit_code': 0, 'openssl_ok': True})
        put(run / 'host/evidence/live-carriers.json', {'carriers': [{'name': 'ws', 'tls': 'consumer' if invocation == 'wss' else 'none', 'cert_sha256': 'a' * 64}] + ([] if invocation == 'wss' else [{'name': 'wt'}])})
        (run / 'host/evidence/wss-cert-sha256').write_text('a' * 64)
        tap = run / 'host/tap'
        tap.mkdir()
        for i, name in enumerate(names, 1):
            data = ('recording-' + name).encode()
            (run / f'page/recording-{name}.rs24').write_bytes(data)
            (tap / f'stream-{i}.rs24').write_bytes(data)
            (tap / f'live-{i}.jsonl').write_text(json.dumps({'carrier': 'wt' if name == 'auto' else 'ws'}, separators=(',', ':')))

def failures(leg):
    return [name for name, ok, _ in driver.evaluate(root, leg, {}) if not ok]

results = []
for leg in ('carriers', 'wss'):
    fixture(leg)
    results.append([leg + ' valid', failures(leg) == []])

for name, file, mutate, expected in [
    ('false gating check', 'page/client-carrier.json', lambda x: x['checks'][0].update(passed=False), 'gating-checks'),
    ('zero streaming legs', 'page/client-carrier.json', lambda x: x.update(legs={}), 'streaming-legs'),
    ('missing required check', 'page/client-carrier.json', lambda x: x.update(checks=[]), 'gating-checks'),
    ('wss plaintext', 'host/evidence/live-carriers.json', lambda x: x['carriers'][0].update(tls='none'), 'wss-tls'),
    ('wrong leaf', 'host/evidence/live-carriers.json', lambda x: x['carriers'][0].update(cert_sha256='b' * 64), 'wss-tls'),
    ('wrong carrier', 'host/evidence/live-carriers.json', lambda x: x['carriers'].append({'name': 'other'}), 'carrier-names'),
    ('host never listened', 'host.json', lambda x: x.update(listened=False), 'host-listened'),
    ('crash exit', 'host.json', lambda x: x.update(exit_code=0xc0000005), 'host-exit'),
    ('early termination', 'host.json', lambda x: x.update(exit_code=1, terminated_after_drain=True, tap_before_termination=True, drain_s=119), 'host-exit'),
    ('openssl missing', 'host.json', lambda x: x.update(openssl_ok=False), 'openssl'),
]:
    fixture('wss')
    path = root / 'wss' / file
    value = json.loads(path.read_text()); mutate(value); put(path, value)
    results.append([name, failures('wss') == ['wss/' + expected]])
for name in ('missing tap', 'empty taps', 'wrong tap carrier', 'different tap bytes'):
    fixture('wss')
    tap = root / 'wss/host/tap'
    if name in ('missing tap', 'empty taps'):
        (tap / 'stream-1.rs24').unlink()
    elif name == 'wrong tap carrier':
        (tap / 'live-1.jsonl').write_text('{"carrier":"wt"}')
    else:
        (tap / 'stream-1.rs24').write_bytes(b'not the recording')
    results.append([name, failures('wss') == ['wss/tap-files']])
fixture('carriers')
(root / 'late/host/tap/stream-1.rs24').unlink()
results.append(['late first ws tap required', failures('carriers') == ['late/tap-files']])
fixture('wss')
p = root / 'wss/host.json'; o = json.loads(p.read_text()); o.update(exit_code=1, terminated_after_drain=True, tap_before_termination=True, drain_s=120); put(p,o)
results.append(['termination after drain accepted', failures('wss') == []])
# Exercise real launch setup through TLS generation, without starting a host or browser.
base = Path(sys.argv[2]) / 'launch'
(base / 'fixture').mkdir(parents=True)
(base / 'import').mkdir()
config = {'fixture': 'fixture', 'import': 'import', 'extension': 'extension',
          'record': 'calibration', 'template': 'host'}

def launch_with_udp(name, invocation, free_udp):
    artifact = base / name
    tcp, udp = MagicMock(), MagicMock()
    tcp.__enter__.return_value = tcp
    udp.__enter__.return_value = udp
    tcp.getsockname.side_effect = [('127.0.0.1', port) for port in range(41000, 41009)]

    def bind_udp(address):
        if address[1] != free_udp:
            raise OSError(errno.EADDRINUSE, 'simulated occupied UDP port')

    udp.bind.side_effect = bind_udp
    with (
        patch.object(driver.socket, 'socket', side_effect=lambda *args: udp if args else tcp),
        patch.object(driver, 'openssl_path', side_effect=ValueError('reached TLS setup')),
        patch.object(driver.subprocess, 'Popen', side_effect=ValueError('reached host launch')) as popen,
        contextlib.redirect_stdout(io.StringIO()),
    ):
        try:
            driver.run_invocation(base, config, base, artifact, invocation, None)
        except ValueError as exc:
            error = str(exc)
        else:
            error = json.loads((artifact / 'host.json').read_text())['error']
    env = popen.call_args.kwargs['env'] if popen.called else {}
    return error, [args[0][1] for args, _ in udp.bind.call_args_list], env

error, udp_ports, _ = launch_with_udp('tcp-only', 'wss', None)
results.append(['WSS reaches TLS setup with all UDP ports occupied',
                error == 'reached TLS setup' and not udp_ports])
error, udp_ports, env = launch_with_udp('dual-port', 'default', 41001)
results.append(['carriers uses the same free TCP and UDP port for WS and WT',
                error == 'reached host launch' and udp_ports == [41000, 41001]
                and env.get('GRC_LIVE_LISTEN') == '127.0.0.1:41001'
                and env.get('GRC_LIVE_CARRIERS') == 'ws,wt'])
error, udp_ports, env = launch_with_udp('dual-port-unavailable', 'default', None)
results.append(['carriers fails clearly when every UDP bind fails',
                error == 'no free TCP+UDP port in eight attempts'
                and udp_ports == list(range(41000, 41008)) and not env])

for cleanup_timeout in (False, True):
    artifact = base / ('timeout' if cleanup_timeout else 'exception')
    observed = {}
    def generate(argv, **kwargs):
        key = Path(argv[argv.index('-keyout') + 1])
        cert = Path(argv[argv.index('-out') + 1])
        key.write_text('private key')
        cert.write_text('public cert')
    class Host:
        def poll(self): return None
        def terminate(self): observed['deleted_before_terminate'] = not observed['key'].exists()
        def wait(self, timeout): raise subprocess.TimeoutExpired('simulated host', timeout)
    def start(argv, **kwargs):
        key = Path(kwargs['env']['GRC_LIVE_TLS_KEY'])
        observed.update(key=key, exists=key.is_file(), outside=not key.is_relative_to(artifact))
        if cleanup_timeout: return Host()
        raise ValueError('simulated failure after key generation')
    def fail_listen(*args, **kwargs): raise ValueError('simulated failure after key generation')
    with contextlib.ExitStack() as stack:
        stack.enter_context(patch.object(driver, 'openssl_path', return_value='/mock/openssl'))
        stack.enter_context(patch.object(driver.subprocess, 'check_output', side_effect=lambda *a, **kw: 'mock openssl' if kw.get('text') else b'public'))
        stack.enter_context(patch.object(driver.subprocess, 'run', side_effect=generate))
        stack.enter_context(patch.object(driver.subprocess, 'Popen', side_effect=start))
        stack.enter_context(patch.object(driver, 'read_json', side_effect=fail_listen))
        stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
        try: driver.run_invocation(base, config, base, artifact, 'wss', None)
        except subprocess.TimeoutExpired: pass
    results.append(['TLS key outside artifacts after ' + ('cleanup timeout' if cleanup_timeout else 'generation exception'),
                    observed.get('exists') and observed.get('outside') and not observed['key'].exists()
                    and not list(artifact.rglob('key.pem'))
                    and (not cleanup_timeout or observed.get('deleted_before_terminate'))])

spec = importlib.util.spec_from_file_location('cft', sys.argv[3])
cft = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cft)
port_contents = '41000\\n/devtools/browser/mock'
read_text = Path.read_text

def probe_with_denied_port(name, persistent):
    artifact = base / name
    now = 0
    reads = 0

    def advance(seconds):
        nonlocal now
        now += seconds

    def start_chrome(argv, **kwargs):
        profile = next(arg.split('=', 1)[1] for arg in argv if arg.startswith('--user-data-dir='))
        (Path(profile) / 'DevToolsActivePort').write_text(port_contents, encoding='utf-8')
        proc = Mock(pid=42)
        proc.poll.return_value = None
        return proc

    def read_port(path, *args, **kwargs):
        nonlocal reads
        if path.name == 'DevToolsActivePort':
            reads += 1
            if persistent or reads == 1:
                raise PermissionError(errno.EACCES, 'simulated sharing violation', path)
        return read_text(path, *args, **kwargs)

    with (
        patch.object(cft.subprocess, 'Popen', side_effect=start_chrome),
        patch.object(cft, 'process_snapshot'),
        patch.object(cft, 'stop_chrome'),
        patch.object(cft, 'time', Mock(monotonic=lambda: now, sleep=advance)),
        patch.object(Path, 'read_text', read_port),
        patch.object(cft, 'CDP', side_effect=ValueError('reached CDP connect')) as cdp,
        contextlib.redirect_stdout(io.StringIO()),
    ):
        try:
            cft.probe_variant(base / 'chrome.exe', base / 'probe.html', artifact, 'mock', [], cft.VERSION)
        except (PermissionError, TimeoutError, ValueError):
            pass
    evidence = artifact / 'mock'
    launch = json.loads((evidence / 'launch.json').read_text())
    if persistent:
        return launch.get('timed_out') is True and 30 <= now < 30.1 and not cdp.called
    return (reads == 2 and cdp.called
            and cdp.call_args.args[0] == 'ws://127.0.0.1:41000/devtools/browser/mock'
            and (evidence / 'DevToolsActivePort').read_text() == port_contents)

results.append(['Chrome probe reaches CDP after a transient port-file access denial',
                probe_with_denied_port('transient-port-denial', False)])
results.append(['Chrome probe times out within the existing deadline on persistent port-file access denial',
                probe_with_denied_port('persistent-port-denial', True)])

def probe_profile_cleanup(name, *, profile_lock=None, bad_probe=False, tree_timeout=False,
                          launcher_timeout=False, late_reply=False, entrypoint=None):
    artifact = base / name
    if entrypoint == 'live':
        binary = base / 'host'
        binary.write_bytes(b'host template')
        config_path = base / 'wlive.json'
        put(config_path, {'template': binary.name, 'template_sha256': hashlib.sha256(binary.read_bytes()).hexdigest()})
    else:
        artifact.mkdir()
    profiles = []
    removals = []
    waits = []
    shutdown_budgets = []
    browser_dirs = []
    executable_removals = []
    permission_resets = []
    denied_unlinks = []
    job = Mock()
    child_running = False
    now = 0
    rmtree = shutil.rmtree
    unlink = os.unlink
    chmod = os.chmod
    read_only_entry = Path('Default/read-only-entry')

    def advance(seconds):
        nonlocal now
        now += seconds

    def sharing_violation(path):
        exc = PermissionError(errno.EACCES, 'simulated sharing violation', path)
        exc.winerror = 32
        return exc

    def start_chrome(argv, **kwargs):
        nonlocal child_running
        profile = Path(next(arg.split('=', 1)[1] for arg in argv if arg.startswith('--user-data-dir=')))
        profiles.append(profile)
        (profile / 'DevToolsActivePort').write_text(port_contents, encoding='utf-8')
        if profile_lock == 'vanished-lock':
            (profile / 'lockfile').touch()
        if profile_lock in ('read-only', 'access-denied'):
            entry = profile / read_only_entry
            entry.parent.mkdir()
            entry.touch()
            chmod(entry, stat.S_IREAD)
        child_running = True
        proc = Mock(pid=42, stdin=io.BytesIO())
        proc.poll.return_value = None
        def wait(timeout):
            waits.append(timeout)
            if launcher_timeout:
                raise cft.subprocess.TimeoutExpired('Chrome launcher', timeout)
        proc.wait.side_effect = wait
        return proc

    def stop_tree(deadline):
        nonlocal child_running, now
        shutdown_budgets.append(deadline - now)
        if tree_timeout:
            now = deadline
            raise TimeoutError('Chrome process tree did not exit')
        if late_reply:
            now += 11
        now += 0.25
        child_running = False

    def remove_tree(path, *args, **kwargs):
        path = Path(path)
        removals.append((path, child_running, now))
        if (child_running or profile_lock == 'persistent'
                or (profile_lock == 'transient' and len(removals) == 1)):
            raise sharing_violation(path / 'Default/Cache/Cache_Data/sqldb0')
        if profile_lock == 'vanished-lock':
            # Python 3.12 calls onerror if Chrome removes the lock after enumeration.
            lock = path / 'lockfile'
            unlink(lock)
            try:
                unlink(lock)
            except FileNotFoundError as exc:
                kwargs['onerror'](os.unlink, str(lock), (type(exc), exc, exc.__traceback__))
        return rmtree(path, *args, **kwargs)

    def unlink_entry(path, *, dir_fd=None):
        if Path(path).name == read_only_entry.name:
            writable = bool(os.stat(path, dir_fd=dir_fd).st_mode & stat.S_IWRITE)
            if not writable or profile_lock == 'access-denied':
                denied_unlinks.append(writable)
                exc = PermissionError(errno.EACCES, 'simulated access denied', path)
                exc.winerror = 5
                raise exc
        unlink(path, dir_fd=dir_fd)

    def clear_read_only(path, mode):
        path = Path(path)
        permission_resets.append((path, mode))
        # Windows chmod changes the read-only attribute and preserves other permissions.
        chmod(path, path.stat().st_mode | (mode & stat.S_IWRITE))

    class BrowserDirectory:
        def __init__(self, *, prefix):
            self.name = cft.tempfile.mkdtemp(prefix=prefix)

        def __enter__(self):
            return self.name

        def __exit__(self, *exc):
            self.cleanup()

        def cleanup(self):
            path = Path(self.name)
            executable_removals.append(path)
            if child_running:
                raise sharing_violation(path)
            rmtree(path)

    def judge(dom, version):
        if bad_probe and len(profiles) == 1:
            raise ValueError('probe pixel mismatch')
        return original_judge(dom, version)

    def fetch(browser_dir):
        browser_dirs.append(browser_dir)
        exe = browser_dir / 'chrome.exe'
        exe.touch()
        return exe

    original_judge = cft.judge_probe
    dom = '<pre id="probe">' + json.dumps({
        'userAgent': f'Chrome/{cft.VERSION}',
        'webTransport': 'function',
        'canvasPixel': [17, 34, 51, 255],
    }) + '</pre>'
    replies = {
        'Browser.getVersion': {'product': f'Chrome/{cft.VERSION}'},
        'Target.createTarget': {'targetId': 'target'},
        'Target.attachToTarget': {'sessionId': 'session'},
        'Runtime.evaluate': {'result': {'value': dom}},
    }
    cdp = Mock()
    def cdp_call(method, *args):
        nonlocal now
        if late_reply and len(profiles) == 1 and method == 'Page.navigate':
            now = 60
        if late_reply and len(profiles) == 1 and method == 'Runtime.evaluate':
            now = min(80, cdp.deadline)
            if now >= cdp.deadline:
                raise TimeoutError('CDP step timed out')
        return replies.get(method, {})
    cdp.call.side_effect = cdp_call
    job.terminate.side_effect = stop_tree
    windows = SimpleNamespace(name='nt', environ=os.environ, sep=os.sep,
                              chmod=clear_read_only, unlink=unlink_entry, rmdir=os.rmdir)
    with (
        patch.object(cft, 'os', windows),
        patch.object(cft, 'time', Mock(monotonic=lambda: now, sleep=advance)),
        patch.object(cft.subprocess, 'Popen', side_effect=start_chrome),
        patch.object(cft.subprocess, 'run', return_value=Mock(returncode=0)),
        patch.object(cft, 'WindowsChromeJob', return_value=job, create=True),
        patch.object(cft, 'CDP', return_value=cdp),
        patch.object(cft, 'judge_probe', side_effect=judge),
        patch.object(cft, 'fetch', side_effect=fetch),
        patch.object(cft, 'executable_version', return_value=cft.VERSION),
        patch.object(cft.tempfile, 'tempdir', str(base)),
        patch.object(cft.tempfile, 'TemporaryDirectory', BrowserDirectory),
        patch.object(os, 'unlink', unlink_entry),
        patch.object(cft.shutil, 'rmtree', side_effect=remove_tree),
        contextlib.redirect_stdout(io.StringIO()) as stdout,
        contextlib.redirect_stderr(io.StringIO()) as stderr,
    ):
        if entrypoint == 'cli':
            with patch.object(sys, 'argv', ['fetch-cft-windows.py', '--out', str(artifact),
                                            '--probe', str(base / 'probe.html')]):
                rc = cft.main()
        elif entrypoint == 'live':
            with (
                patch.object(driver, 'os', windows),
                patch.object(driver, 'importlib') as importer,
                patch.object(driver.platform, 'platform', return_value='Windows'),
                patch.dict(os.environ, W_RUN_ARTIFACT_DIR=str(artifact)),
                patch.object(sys, 'argv', ['wlive-driver.py', '--config', str(config_path),
                                           '--repo', str(base), '--leg', 'wss']),
            ):
                importer.util.module_from_spec.return_value = cft
                rc = driver.main()
        else:
            try:
                cft.probe(base / 'chrome.exe', base / 'probe.html', artifact, cft.VERSION)
            except (OSError, ValueError, cft.subprocess.TimeoutExpired) as exc:
                probe_error = str(exc)
            else:
                probe_error = ''
    result = artifact / 'probe-result.json'
    selected = json.loads(result.read_text())['variant'] if result.exists() else None
    launch = json.loads((artifact / 'cdp-swiftshader' / 'launch.json').read_text())
    shutdown_log = (f'wlive-probe cdp-swiftshader Chrome shutdown: '
                    f'tree_exit_confirmed={str(not tree_timeout).lower()} '
                    f'launcher_reaped={str(not (tree_timeout or launcher_timeout)).lower()}')
    confirmed_status = shutdown_log in stdout.getvalue().splitlines()
    if tree_timeout or launcher_timeout:
        shutdown_error = 'Chrome process tree did not exit' if tree_timeout else 'Chrome launcher'
        primary_error = 'probe pixel mismatch' if bad_probe else shutdown_error
        if entrypoint:
            for browser_dir in browser_dirs:
                if browser_dir.exists():
                    rmtree(browser_dir)
            if (rc != 1 or executable_removals != browser_dirs or len(browser_dirs) != 1
                    or 'wlive-probe browser cleanup:' not in stderr.getvalue()
                    or 'simulated sharing violation' not in stderr.getvalue()):
                return False
            if entrypoint == 'live':
                probe_error = next((line for line in stdout.getvalue().splitlines() if line.startswith('FAIL launch:')), '')
            else:
                probe_error = next((line for line in stderr.getvalue().splitlines() if line.startswith('fetch-cft-windows:')), '')
        return (confirmed_status and not result.exists() and not launch['ok']
                and len(profiles) == 1 and profiles[0].exists()
                and not removals and bool(waits) == launcher_timeout
                and shutdown_error in launch.get('cleanup_error', '')
                and primary_error in launch.get('error', '') and primary_error in probe_error)
    if late_reply:
        return (confirmed_status and selected == 'cdp-swiftshader' and launch['ok'] and len(profiles) == 1
                and cdp.deadline == 90 and shutdown_budgets == [15] and waits == [3.75] and now == 91.25)
    if bad_probe:
        return (confirmed_status and selected == 'cdp-disable-gpu' and not launch['ok'] and len(set(profiles)) == 2
                and all(not alive for _, alive, _ in removals)
                and 'probe pixel mismatch' in launch['error']
                and 'simulated sharing violation' in launch.get('cleanup_error', ''))
    if profile_lock == 'access-denied':
        return (confirmed_status and not result.exists() and not launch['ok'] and len(profiles) == 2
                and all((profile / read_only_entry).exists() for profile in profiles)
                and 'simulated access denied' in launch.get('cleanup_error', '')
                and 'all probe variants failed' in probe_error)
    if (not confirmed_status or selected != 'cdp-swiftshader' or not launch['ok'] or len(profiles) != 1
            or any(path != profiles[0] or alive for path, alive, _ in removals)):
        return False
    if profile_lock == 'persistent':
        return (len(removals) > 1 and now == 15 and removals[-1][2] < 15
                and profiles[0].exists() and 'simulated sharing violation' in launch.get('cleanup_error', ''))
    if profile_lock == 'transient':
        return (len(removals) == 2 and 0.25 < removals[-1][2] < 15
                and not profiles[0].exists() and 'cleanup_error' not in launch)
    if profile_lock == 'read-only':
        entry = profiles[0] / read_only_entry
        return (denied_unlinks == [False]
                and permission_resets == [(entry.parent, stat.S_IWRITE), (entry, stat.S_IWRITE)]
                and not profiles[0].exists() and 'cleanup_error' not in launch)
    return len(removals) == 1 and not profiles[0].exists() and 'cleanup_error' not in launch

results.append(['Chrome accepts a profile lock that disappears during cleanup',
                probe_profile_cleanup('profile-vanished-lock', profile_lock='vanished-lock')])
results.append(['Chrome waits for a surviving child before removing the profile',
                probe_profile_cleanup('profile-child-exit')])
results.append(['Chrome retries a transient profile sharing violation after shutdown',
                probe_profile_cleanup('profile-transient-lock', profile_lock='transient')])
results.append(['Chrome keeps SwiftShader selected after removing a read-only profile entry',
                probe_profile_cleanup('profile-read-only', profile_lock='read-only')])
results.append(['Chrome fails the probe when a profile entry stays undeletable',
                probe_profile_cleanup('profile-access-denied', profile_lock='access-denied')])
results.append(['Chrome logs a persistent profile sharing violation at the deadline and keeps the verdict',
                probe_profile_cleanup('profile-locked', profile_lock='persistent')])
results.append(['Chrome keeps the original probe failure when profile removal hits a sharing violation',
                probe_profile_cleanup('profile-bad-probe', profile_lock='persistent', bad_probe=True)])
results.append(['Chrome fails the attempt and preserves the profile when its process tree times out',
                probe_profile_cleanup('profile-tree-timeout', tree_timeout=True)])
results.append(['Chrome fails the attempt when the launcher cannot be reaped',
                probe_profile_cleanup('profile-launcher-timeout', launcher_timeout=True)])
results.append(['Chrome preserves the DOM failure when its process tree also times out',
                probe_profile_cleanup('profile-bad-probe-tree-timeout', bad_probe=True, tree_timeout=True)])
results.append(['Chrome accepts a CDP reply at 80 s and keeps a bounded shutdown budget',
                probe_profile_cleanup('profile-shutdown-budget', late_reply=True)])
results.append(['Chrome CLI fails without publishing success when a surviving child locks the executable',
                probe_profile_cleanup('profile-cli-tree-timeout', tree_timeout=True, entrypoint='cli')])
results.append(['Live driver keeps the Chrome shutdown verdict when executable cleanup fails',
                probe_profile_cleanup('profile-live-tree-timeout', tree_timeout=True, entrypoint='live')])

driver.shutil.which = lambda _: None
if driver.os.name != 'nt':
    try: driver.openssl_path()
    except ValueError as exc: results.append(['missing resolved openssl fails by name', 'openssl:' in str(exc)])
    else: results.append(['missing resolved openssl fails by name', False])
print(json.dumps(results))
`,
      fileURLToPath(new URL("../lib/wlive-driver.py", import.meta.url)),
      root,
      fileURLToPath(new URL("../fetch-cft-windows.py", import.meta.url)),
    ],
    { encoding: "utf8" },
  );
  if (judge.status !== 0) console.error(judge.stderr);
  check("driver synthetic evaluator executed", judge.status === 0);
  if (judge.status === 0)
    for (const [name, ok] of JSON.parse(judge.stdout) as [string, boolean][])
      check(name, ok);
} finally {
  removeSelfTestTempDir(root);
}
console.log(`self-test-wlive-driver: ${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
