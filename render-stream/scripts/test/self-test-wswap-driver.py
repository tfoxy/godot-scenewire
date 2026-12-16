#!/usr/bin/env python3
"""Run the portable swap modes without launching Godot or the TypeScript checker."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

LIB = Path(__file__).resolve().parents[1] / 'lib'


def load(name):
    spec = importlib.util.spec_from_file_location(name, LIB / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


driver = load('wswap-driver')
w_run = load('w-run')


class SwapModes(unittest.TestCase):
    def setUp(self):
        scratch = LIB.parents[2] / '.local'
        scratch.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix='wswap-', dir=scratch)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.out = self.root / 'out'
        self.bundle = self.root / 'bundle'
        self.config = self.bundle / 'wswap/wswap.json'
        self.config.parent.mkdir(parents=True)
        template = b'synthetic template'
        self.config.with_name('template').write_bytes(template)
        driver.write_json(self.config, {
            'target': 'windows', 'template': 'template',
            'template_sha256': hashlib.sha256(template).hexdigest(),
        })
        self.repo = self.root / 'repo'
        checker = self.repo / 'render-stream/scripts/check-g8sw.ts'
        checker.parent.mkdir(parents=True)
        checker.touch()
        self.launch = self.enterContext(patch.object(driver, 'run_leg', side_effect=self.run_leg))
        self.process = self.enterContext(patch.object(driver.subprocess, 'run', side_effect=self.run_checker))
        self.enterContext(patch.object(driver.shutil, 'which', return_value='pnpm'))
        self.output = io.StringIO()
        self.enterContext(redirect_stdout(self.output))
        self.enterContext(patch.dict(os.environ, {
            'W_RUN_ARTIFACT_DIR': str(self.out), 'WSWAP_REPO_ROOT': str(self.repo),
            'GITHUB_STEP_SUMMARY': '',
        }))

    def run_driver(self, *flags):
        with patch.object(sys, 'argv', ['wswap-driver', '--config', str(self.config), *map(str, flags)]):
            return driver.main()

    @staticmethod
    def write_leg(directory, leg, invariant=True, hz=100):
        run = directory / 'g8sw/short' / leg
        (run / 'evidence').mkdir(parents=True)
        (run / 'exit-code.txt').write_text('0', encoding='utf-8')
        (run / 'stdout.log').touch()
        driver.write_json(run / 'leg.json', {'exit': 0, 'wall_s': 1.0})
        row = {
            'phase': 'armed', 'net_module': False, 'platform': 'windows',
            'tsc_invariant': invariant, 'tsc_hz': hz,
        }
        (run / 'evidence/swap-cycle.jsonl').write_text(json.dumps(row) + '\n', encoding='utf-8')

    def run_leg(self, base, config, directory, leg, repo, label):
        self.write_leg(directory, leg)
        return 0

    def run_checker(self, argv, **kwargs):
        report = Path(argv[argv.index('--json') + 1])
        driver.write_json(report, {
            'passed': True,
            'checks': [{'id': check, 'passed': True, 'detail': 'synthetic'} for check in driver.CHECKS],
        })
        return subprocess.CompletedProcess(argv, 0)

    def shards(self, *, distinct_clocks=False):
        groups = (('swap', 'control', 'sabotage-keep-served'), ('warm-workers', 'sabotage-keep-listener'),
                  ('sabotage-keep-hub', 'sabotage-skip-mirror-reset'))
        roots = []
        for i, group in enumerate(groups, 1):
            root = self.root / f'wswap-legs-{i}'
            roots.append(root)
            for leg in group:
                if distinct_clocks and i > 1:
                    self.write_leg(root, leg, invariant=False, hz=100 + i)
                else:
                    self.write_leg(root, leg)
        return roots

    def test_shard_runs_only_selected_legs_without_checker(self):
        legs = ['swap', 'control', 'sabotage-keep-served']
        self.assertEqual(self.run_driver('--legs', ','.join(legs)), 0)
        self.assertEqual([call.args[3] for call in self.launch.call_args_list], legs)
        self.process.assert_not_called()
        self.assertFalse((self.out / 'wswap-summary.json').exists())

    def test_shard_rejects_unknown_or_duplicate_legs(self):
        for names, problem in (('swap,unknown', 'unknown'), ('swap,swap', 'duplicate')):
            with self.subTest(names=names), redirect_stderr(io.StringIO()) as err:
                with self.assertRaises(SystemExit) as exc:
                    self.run_driver('--legs', names)
                self.assertEqual(exc.exception.code, 2)
                self.assertIn(problem, err.getvalue())
        self.launch.assert_not_called()
        self.process.assert_not_called()

    def test_control_cannot_run_apart_from_the_legs_it_baselines(self):
        with redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit) as exc:
            self.run_driver('--legs', 'control')
        self.assertEqual(exc.exception.code, 2)
        self.assertIn('must run together: swap, control, sabotage-keep-served', err.getvalue())
        self.launch.assert_not_called()
        self.process.assert_not_called()

    def test_judge_rejects_missing_and_duplicate_legs(self):
        roots = self.shards()
        shutil.rmtree(roots[-1])
        with self.assertRaisesRegex(ValueError, 'missing legs: sabotage-keep-hub, sabotage-skip-mirror-reset'):
            self.run_driver('--judge', '--from', *roots)
        self.write_leg(roots[1], 'swap')
        with self.assertRaisesRegex(ValueError, 'duplicate legs: swap'):
            self.run_driver('--judge', '--from', *roots)
        self.launch.assert_not_called()
        self.process.assert_not_called()

    def test_failed_matrix_is_saved_and_reported_when_assembly_fails(self):
        roots = self.shards()
        shutil.rmtree(roots[-1])
        with self.assertRaisesRegex(ValueError, 'missing legs: sabotage-keep-hub, sabotage-skip-mirror-reset'):
            self.run_driver('--judge', '--shards-result', 'failure', '--from', *roots)
        self.assertIn('FAIL wswap/shards: matrix result was failure', self.output.getvalue())
        self.assertEqual(driver.read_json(self.out / 'shards.json'), 'failure')
        self.launch.assert_not_called()
        self.process.assert_not_called()

    def test_failed_matrix_is_reported_once_when_summary_raises(self):
        roots = self.shards()
        records = roots[0] / 'g8sw/short/swap/evidence/swap-cycle.jsonl'
        records.write_text('{"tsc_hz":', encoding='utf-8')
        with self.assertRaises(json.JSONDecodeError):
            self.run_driver('--judge', '--shards-result', 'failure', '--from', *roots)
        self.assertEqual(self.output.getvalue().count('FAIL wswap/shards: matrix result was failure'), 1)

    def test_judge_matches_default_checker_and_harness(self):
        self.assertEqual(self.run_driver(), 0)
        default_argv = self.process.call_args.args[0]
        default_checks = driver.evaluate(self.out, 0)
        expected_names = [f'{leg}/{name}' for leg in driver.LEGS
                          for name in ('exit', 'fixture-errors', 'net-module')]
        self.assertEqual([c[0] for c in default_checks], expected_names + ['checker-exit', 'checker-results'])
        self.assertTrue(all(c[1] for c in default_checks))
        self.assertFalse((self.out / 'shards.json').exists())
        self.assertEqual(self.run_driver('--evaluate-only', self.out), 0)
        summary = (self.out / 'wswap-summary.json').read_bytes()
        shutil.rmtree(self.out)
        self.launch.reset_mock()
        self.process.reset_mock()
        self.assertEqual(self.run_driver('--judge', '--shards-result', 'success', '--from', *self.shards()), 0)
        self.launch.assert_not_called()
        self.process.assert_called_once()
        self.assertEqual(self.process.call_args.args[0], default_argv)
        self.assertEqual(driver.evaluate(self.out, 0), default_checks)
        self.assertEqual((self.out / 'wswap-summary.json').read_bytes(), summary)
        self.assertEqual(driver.read_json(self.out / 'shards.json'), 'success')
        self.assertEqual(self.run_driver('--evaluate-only', self.out), 0)

    def test_judge_uses_the_swap_legs_clock(self):
        roots = self.shards(distinct_clocks=True)
        self.assertEqual(self.run_driver('--judge', '--from', *reversed(roots)), 0)
        summary = driver.read_json(self.out / 'wswap-summary.json')
        self.assertIs(summary['tsc_invariant'], True)
        self.assertEqual(summary['tsc_hz'], 100)

    def write_w_run_manifest(self):
        entry = {'name': 'wswap', 'exe': 'wswap/driver.py', 'interpreter': 'python',
                 'timeout_s': 1500, 'args': ['--config', str(self.config)]}
        driver.write_json(self.config.with_name('manifest.json'), {
            'schema': 'render-stream-w-manifest/1', 'tests': [entry], 'imports_only': [], 'sabotage': [],
        })
        driver.write_json(self.bundle / 'toolchain.json', {})

    def run_failed_swap_matrix(self, roots):
        self.write_w_run_manifest()

        def run_process(argv, **kwargs):
            if argv[0] == 'pnpm':
                return self.run_checker(argv, **kwargs)
            with (patch.object(sys, 'argv', argv[2:]), patch.dict(os.environ, kwargs['env']),
                  redirect_stdout(io.StringIO()) as output):
                rc = driver.main()
            kwargs['stdout'].write(output.getvalue().encode())
            return subprocess.CompletedProcess(argv, rc)

        args = ['w-run', '--suite', 'swap', '--bundle', str(self.bundle), '--out', str(self.out),
                '--imports-tool', 'unused', '--judge', '--shards-result', 'failure',
                '--from', *map(str, roots)]
        with patch.object(sys, 'argv', args), patch.object(w_run.platform, 'platform', return_value='Windows'):
            self.process.side_effect = run_process
            self.assertEqual(w_run.main(), 1)

    def test_failed_matrix_fails_w_run_report_with_complete_evidence(self):
        self.run_failed_swap_matrix(self.shards())
        assembled = self.out / 'artifacts/wswap'
        self.assertTrue(all(ok for _, ok, _ in driver.evaluate(assembled, 0)))
        self.assertEqual(driver.summary_problems(driver.read_json(assembled / 'wswap-summary.json')), [])
        report = driver.read_json(self.out / 'validate-summary.json')
        self.assertEqual(report['failed'], 1)
        self.assertEqual(report['runs'][0]['failing'], ['wswap'])
        log = self.out / 'evidence/windows-win/wswap.log'
        self.assertIn('FAIL wswap/shards: matrix result was failure', log.read_text(encoding='utf-8'))
        with redirect_stdout(io.StringIO()) as replay:
            self.assertEqual(self.run_driver('--evaluate-only', assembled), 1)
        self.assertIn('FAIL wswap/shards: matrix result was failure', replay.getvalue())
        self.assertEqual(driver.read_json(assembled / 'shards.json'), 'failure')

    def test_failed_matrix_verdict_survives_diagnostics_tail(self):
        roots = self.shards()
        run = roots[0] / 'g8sw/short/swap'
        (run / 'exit-code.txt').write_text('1', encoding='utf-8')
        (run / 'stdout.log').write_bytes((b'host ' + b'x' * 200 + b'\n') * 200 + b'last host line\n')
        self.run_failed_swap_matrix(roots)

        evidence = (self.out / 'evidence/windows-win/wswap.log').read_bytes()
        self.assertEqual(len(evidence), 20 * 1024)
        self.assertIn(b'last host line\n', evidence)
        self.assertIn(b'FAIL wswap/shards: matrix result was failure\n', evidence)

    def test_mirror_scan_failure_keeps_host_and_mirror_tails_in_shard(self):
        self.write_w_run_manifest()
        config = driver.read_json(self.config)
        config.update({'fixture': 'fixture', 'import': 'imports', 'extension': 'unused', 'record': 'unused'})
        driver.write_json(self.config, config)
        for name in ('fixture', 'imports'):
            self.config.with_name(name).mkdir()

        def run_process(argv, **kwargs):
            stream = kwargs['stdout']
            if argv[0] == str(self.config.with_name('template')):
                run = kwargs['cwd']
                self.assertEqual(run.name, 'swap')
                stream.write(b'host line\n' * 4096 + b'host failure context\n')
                (run / 'evidence/swap-cycle.jsonl').write_bytes(b'{}\n' * 23000)
                return subprocess.CompletedProcess(argv, 0)
            if argv[0] == 'pnpm':
                self.assertTrue(kwargs['check'])
                self.assertIn('--capture', argv)
                stream.write(b'mirror line\n' * 4096 + b'mirror scan failed\n')
                raise subprocess.CalledProcessError(1, argv)
            self.assertEqual(argv[0], sys.executable)
            with (patch.object(sys, 'argv', argv[2:]), patch.dict(os.environ, kwargs['env']),
                  redirect_stdout(io.StringIO()) as output):
                with self.assertRaises(SystemExit) as driver_exit:
                    runpy.run_path(driver.__file__, run_name='__main__')
            stream.write(output.getvalue().encode('utf-8'))
            return subprocess.CompletedProcess(argv, driver_exit.exception.code)

        args = ['w-run', '--suite', 'swap', '--bundle', str(self.bundle), '--out', str(self.out),
                '--imports-tool', 'unused', '--label', 'windows-swap',
                '--legs', 'swap,control,sabotage-keep-served']
        with patch.object(sys, 'argv', args), patch.object(w_run.platform, 'platform', return_value='Windows'):
            self.process.side_effect = run_process
            self.assertEqual(w_run.main(), 1)
        shard = self.out / 'artifacts/wswap'
        self.assertFalse((shard / 'g8sw/short/control').exists())
        log = (shard / 'wswap.log').read_bytes()
        self.assertIn(b'host failure context', log)
        self.assertIn(b'mirror scan failed', log)
        self.assertLessEqual(len(log), 20 * 1024)
        self.assertEqual(log, (self.out / 'evidence/windows-swap/wswap.log').read_bytes())


if __name__ == '__main__':
    unittest.main(verbosity=2)
