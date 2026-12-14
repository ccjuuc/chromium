#!/usr/bin/env python3
# Copyright 2026 The Chromium Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

"""Convert the active FlClash AnyTLS nodes into a local Xenon catalog."""

import argparse
import ipaddress
import json
import os
from pathlib import Path
import re
import sys
import tempfile
from urllib.parse import quote, urlencode


_SOURCE_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(_SOURCE_ROOT))
from third_party import pyyaml


_FIELDS = {
    'name', 'type', 'server', 'port', 'password', 'sni', 'skip-cert-verify', 'udp',
}
_MAX_CATALOG_BYTES = 1024 * 1024
_MAX_NODES = 512
_DNS_LABEL = re.compile(r'[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?')
_CONTROL_CHARACTER = re.compile(r'[\x00-\x1f\x7f]')


class ImportErrorDetail(Exception):
  """An import failure whose message contains no configuration values."""


def _string(node, key, index):
  value = node.get(key)
  if (not isinstance(value, str) or not value.strip()
      or _CONTROL_CHARACTER.search(value)):
    raise ImportErrorDetail(f'Proxy entry {index} has an invalid {key} field.')
  return value


def _boolean(node, key, index):
  value = node.get(key, False)
  if not isinstance(value, bool):
    raise ImportErrorDetail(f'Proxy entry {index} requires a boolean {key}.')
  return value


def _dns_name(value, field, index):
  labels = value.removesuffix('.').split('.')
  if len(value.removesuffix('.')) > 253 or not all(
      _DNS_LABEL.fullmatch(label) for label in labels):
    raise ImportErrorDetail(f'Proxy entry {index} has an invalid {field} host.')
  return value


def _server_host(value, index):
  if value.startswith('[') and value.endswith(']'):
    value = value[1:-1]
  try:
    address = ipaddress.ip_address(value)
  except ValueError:
    return _dns_name(value, 'server', index)
  if address.version == 6:
    if address.scope_id is not None:
      raise ImportErrorDetail(f'Proxy entry {index} uses a scoped IPv6 address.')
    return f'[{address}]'
  return str(address)


def _server_name(value, index):
  try:
    ipaddress.ip_address(value.removesuffix('.'))
  except ValueError:
    return _dns_name(value, 'sni', index)
  raise ImportErrorDetail(f'Proxy entry {index} requires a DNS name for sni.')


def _read_catalog(source):
  try:
    with source.open(encoding='utf-8-sig') as stream:
      config = pyyaml.safe_load(stream)
  except (OSError, UnicodeError):
    raise ImportErrorDetail('Could not read the FlClash YAML file.') from None
  except (pyyaml.YAMLError, RecursionError):
    raise ImportErrorDetail('The FlClash YAML file is invalid.') from None

  if not isinstance(config, dict) or not isinstance(config.get('proxies'), list):
    raise ImportErrorDetail('The FlClash YAML file needs a proxies list.')

  nodes = []
  names = set()
  ignored_count = 0
  udp_count = 0
  insecure_count = 0
  for index, node in enumerate(config['proxies'], 1):
    if not isinstance(node, dict) or not isinstance(node.get('type'), str):
      raise ImportErrorDetail(f'Proxy entry {index} needs a proxy type.')
    if node['type'] != 'anytls':
      ignored_count += 1
      continue
    if node.keys() - _FIELDS:
      raise ImportErrorDetail(f'AnyTLS proxy entry {index} has unsupported fields.')

    name = _string(node, 'name', index)
    if '://' in name:
      raise ImportErrorDetail(f'AnyTLS proxy entry {index} needs a display name.')
    if name in names:
      raise ImportErrorDetail(f'AnyTLS proxy entry {index} repeats a node name.')
    names.add(name)
    host = _server_host(_string(node, 'server', index), index)
    port = node.get('port')
    if type(port) is not int or not 1 <= port <= 65535:
      raise ImportErrorDetail(f'Proxy entry {index} requires a valid integer port.')
    password = _string(node, 'password', index)
    udp_count += _boolean(node, 'udp', index)
    query = {}
    if 'sni' in node:
      query['sni'] = _server_name(_string(node, 'sni', index), index)
    if _boolean(node, 'skip-cert-verify', index):
      insecure_count += 1
      query['insecure'] = '1'
    uri = f'anytls://{quote(password, safe="")}@{host}:{port}'
    if query:
      uri += '?' + urlencode(query)
    nodes.append({'name': name, 'uri': uri})

  if len(nodes) > _MAX_NODES:
    raise ImportErrorDetail(f'The Xenon catalog supports up to {_MAX_NODES} nodes.')
  if not nodes:
    raise ImportErrorDetail('The FlClash YAML file contains no AnyTLS nodes.')
  catalog_json = json.dumps({'nodes': nodes}, ensure_ascii=False, indent=2)
  catalog = (catalog_json + '\n').encode('utf-8')
  if len(catalog) > _MAX_CATALOG_BYTES:
    raise ImportErrorDetail('The Xenon node catalog exceeds the 1 MiB limit.')
  return catalog, len(nodes), ignored_count, udp_count, insecure_count


def _write_catalog(source, output, catalog):
  try:
    target = output.resolve()
    if target == source.resolve() or (target.exists() and target.samefile(source)):
      raise ImportErrorDetail('The catalog path must differ from the FlClash file.')
    if target.is_relative_to(_SOURCE_ROOT):
      raise ImportErrorDetail('Choose a catalog path outside the source checkout.')
    if output.is_symlink():
      raise ImportErrorDetail('The catalog path must not be a symbolic link.')

    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
      with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as stream:
        temporary = Path(stream.name)
        stream.write(catalog)
        stream.flush()
        os.fsync(stream.fileno())
      os.replace(temporary, target)
    finally:
      if temporary is not None:
        temporary.unlink(missing_ok=True)
  except (OSError, UnicodeError, ValueError):
    raise ImportErrorDetail('Could not write the Xenon node catalog.') from None


def main():
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument('--source', type=Path,
                      help='FlClash YAML file. Defaults to the active Windows file.')
  parser.add_argument('--output', type=Path,
                      help='Catalog path. Defaults to Xenon Proxy Nodes.json in the xlb153 user data root.')
  parser.add_argument('--check', action='store_true',
                      help='Validate and count nodes without writing a catalog.')
  args = parser.parse_args()
  try:
    source = args.source
    if source is None:
      appdata = os.environ.get('APPDATA')
      if not appdata:
        raise ImportErrorDetail('Provide --source when APPDATA is unavailable.')
      source = Path(appdata) / 'com.follow' / 'clash' / 'config.yaml'
    catalog, count, ignored, udp, insecure = _read_catalog(source)
    if not args.check:
      output = args.output
      if output is None:
        local_appdata = os.environ.get('LOCALAPPDATA')
        if not local_appdata:
          raise ImportErrorDetail('Provide --output when LOCALAPPDATA is unavailable.')
        output = (Path(local_appdata) / 'xlb153' / 'User Data'
                  / 'Xenon Proxy Nodes.json')
      _write_catalog(source, output, catalog)
  except (ImportErrorDetail, UnicodeError) as error:
    message = (str(error) if isinstance(error, ImportErrorDetail)
               else 'The FlClash YAML contains invalid text.')
    print(message, file=sys.stderr)
    return 1

  action = 'Validated' if args.check else 'Imported'
  print(f'{action} {count} AnyTLS nodes.')
  if ignored:
    print(f'Skipped {ignored} non-AnyTLS proxies.')
  if udp:
    print(f'{udp} nodes request UDP in FlClash. Xenon uses these nodes for TCP.')
  if insecure:
    print(f'{insecure} nodes retain FlClash\'s per-node TLS verification exemption.')
  return 0


if __name__ == '__main__':
  sys.exit(main())
