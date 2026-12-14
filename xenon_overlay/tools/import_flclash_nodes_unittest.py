#!/usr/bin/env python3
# Copyright 2026 The Chromium Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from urllib.parse import parse_qs, unquote, urlsplit


_IMPORTER = Path(__file__).with_name('import_flclash_nodes.py')
_TEST_PASSWORD = 'fixture-@:/&%#密码'
_YAML = f'''proxies:
  - name: 测试节点
    type: anytls
    server: 2001:db8::1
    port: 8443
    password: '{_TEST_PASSWORD}'
    sni: tls.example.test
    skip-cert-verify: true
    udp: true
  - name: Verified node
    type: anytls
    server: proxy.example.test
    port: 443
    password: fixture-verified
  - name: Different protocol
    type: ss
'''


class ImportFlClashNodesTest(unittest.TestCase):

  def setUp(self):
    temporary = tempfile.TemporaryDirectory(prefix='xenon-flclash-test-')
    self.addCleanup(temporary.cleanup)
    self.directory = Path(temporary.name)
    self.source = self.directory / 'config.yaml'
    self.output = self.directory / 'Xenon Proxy Nodes.json'
    self.source.write_text(_YAML, encoding='utf-8')

  def run_import(self, *args, output=None):
    return subprocess.run([
        sys.executable, '-B', str(_IMPORTER), '--source', str(self.source),
        '--output', str(self.output if output is None else output), *args,
    ], capture_output=True, encoding='utf-8', check=False)

  def test_serializes_only_anytls_and_preserves_per_node_tls(self):
    source_before = self.source.read_bytes()
    result = self.run_import()
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertIn('Imported 2 AnyTLS nodes', result.stdout)
    self.assertIn('Skipped 1 non-AnyTLS', result.stdout)
    self.assertIn('1 nodes request UDP', result.stdout)
    self.assertNotIn(_TEST_PASSWORD, result.stdout + result.stderr)
    self.assertEqual(self.source.read_bytes(), source_before)

    catalog = json.loads(self.output.read_text(encoding='utf-8'))
    self.assertEqual(set(catalog), {'nodes'})
    insecure, verified = catalog['nodes']
    self.assertEqual(insecure['name'], '测试节点')
    uri = urlsplit(insecure['uri'])
    self.assertEqual((uri.scheme, uri.hostname, uri.port),
                     ('anytls', '2001:db8::1', 8443))
    self.assertEqual(unquote(uri.username), _TEST_PASSWORD)
    self.assertIsNone(uri.password)
    self.assertEqual(parse_qs(uri.query), {
        'sni': ['tls.example.test'], 'insecure': ['1'],
    })
    self.assertEqual(verified['uri'],
                     'anytls://fixture-verified@proxy.example.test:443')

  def test_check_does_not_write(self):
    result = self.run_import('--check')
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertIn('Validated 2 AnyTLS nodes', result.stdout)
    self.assertFalse(self.output.exists())

  def test_validation_failure_keeps_existing_catalog(self):
    self.output.write_bytes(b'existing catalog')
    for original, replacement, expected_error in (
        ('udp: true', 'client-fingerprint: synthetic-value',
         'has unsupported fields'),
        ('sni: tls.example.test', 'sni: 192.0.2.4',
         'requires a DNS name for sni'),
        ('skip-cert-verify: true', 'skip-cert-verify: "true"',
         'requires a boolean skip-cert-verify'),
    ):
      with self.subTest(expected_error=expected_error):
        self.source.write_text(_YAML.replace(original, replacement),
                               encoding='utf-8')
        result = self.run_import()
        self.assertEqual(result.returncode, 1)
        self.assertIn(expected_error, result.stderr)
        self.assertNotIn(_TEST_PASSWORD, result.stdout + result.stderr)
        self.assertEqual(self.output.read_bytes(), b'existing catalog')
        self.assertEqual(set(self.directory.iterdir()), {self.source, self.output})

  def test_yaml_parse_error_does_not_echo_credentials(self):
    self.source.write_text(f'proxies: [password: {_TEST_PASSWORD}',
                           encoding='utf-8')
    result = self.run_import()
    self.assertEqual(result.returncode, 1)
    self.assertIn('YAML file is invalid', result.stderr)
    self.assertNotIn(_TEST_PASSWORD, result.stdout + result.stderr)
    self.assertFalse(self.output.exists())

  def test_refuses_to_overwrite_source(self):
    source_before = self.source.read_bytes()
    result = self.run_import(output=self.source)
    self.assertEqual(result.returncode, 1)
    self.assertIn('must differ from the FlClash file', result.stderr)
    self.assertEqual(self.source.read_bytes(), source_before)


if __name__ == '__main__':
  unittest.main()
