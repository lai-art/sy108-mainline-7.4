#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare fixed OpenWrt sources, the SY108 target and standard feeds."""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent / 'lib'))
from workspace import PROJECT, OPENWRT, LINUX, IMAGE, docker, run


def checkout(url, commit, destination, ref=None):
    if destination.exists():
        subprocess.run(['git', '-C', str(destination), 'cat-file', '-e', commit + '^{commit}'], check=True)
        head = subprocess.check_output(
            ['git', '-C', str(destination), 'rev-parse', 'HEAD^{commit}'], text=True
        ).strip()
        if head != commit:
            ancestor = subprocess.run(
                ['git', '-C', str(destination), 'merge-base', '--is-ancestor', commit, 'HEAD']
            ).returncode == 0
            if not ancestor:
                raise SystemExit(
                    f'Existing checkout {destination} is at {head}, not pinned commit {commit}'
                )
            status = subprocess.check_output(
                ['git', '-C', str(destination), 'status', '--porcelain'], text=True
            ).strip()
            if status:
                raise SystemExit(f'Existing checkout {destination} has uncommitted changes')
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['git', 'init', str(destination)], check=True)
    subprocess.run(['git', '-C', str(destination), 'remote', 'add', 'origin', url], check=True)
    # Upstream mirrors occasionally drop a connection mid-fetch; retry with a
    # short backoff instead of failing the whole image build.
    for attempt in range(1, 4):
        result = subprocess.run(
            ['git', '-C', str(destination), 'fetch', '--depth=1', '--no-tags', 'origin', ref or commit],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        )
        if result.returncode == 0:
            break
        print(f'fetch attempt {attempt} failed: {result.stderr.decode(errors="replace")[-400:]}', flush=True)
        time.sleep(10 * attempt)
    else:
        raise SystemExit(f'Unable to fetch {commit} from {url}')
    subprocess.run(['git', '-C', str(destination), 'checkout', '--detach', commit], check=True)


def apply_platform(kernel):
    """Apply the platform patch on top of the pinned upstream kernel tag."""
    patch_rel = kernel.get('platform_patch')
    if not patch_rel:
        return
    patch = PROJECT / patch_rel
    expected = kernel.get('platform_patch_sha256')
    if expected:
        actual = hashlib.sha256(patch.read_bytes()).hexdigest()
        if actual != expected:
            raise SystemExit(f'Kernel platform patch checksum mismatch: {actual}')
    applied = subprocess.run(
        ['git', '-C', str(LINUX), 'apply', '--reverse', '--check', str(patch)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    ).returncode == 0
    if applied:
        return
    subprocess.run(['git', '-C', str(LINUX), 'apply', str(patch)], check=True)
    subprocess.run(['git', '-C', str(LINUX), 'add', '-A'], check=True)
    subprocess.run(
        ['git', '-C', str(LINUX), '-c', 'user.name=sy108', '-c', 'user.email=sy108@localhost',
         'commit', '-q', '-m', 'platform: SY108 UDX710 support for Linux 7.4'],
        check=True,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--linux-url', help='Optional Linux repository URL override')
    p.add_argument('--openwrt-url', help='Optional OpenWrt mirror URL override')
    p.add_argument('--skip-container', action='store_true')
    a = p.parse_args()
    kernel = json.loads((PROJECT / 'manifests/kernel.json').read_text())
    linux_url = a.linux_url or kernel.get('repo') or kernel.get('upstream')
    if not LINUX.exists() and not linux_url:
        p.error('Provide --linux-url or set SY108_LINUX to the Linux checkout')
    linux_commit = kernel.get('upstream_commit') or kernel['commit']
    linux_ref = f"refs/tags/{kernel['upstream_tag']}" if kernel.get('upstream_tag') else None
    checkout(linux_url, linux_commit, LINUX, linux_ref)
    apply_platform(kernel)
    subprocess.run([sys.executable, str(PROJECT / 'tools/build/kernel-source.py')], check=True)
    lock = json.loads((PROJECT / 'manifests/openwrt.json').read_text())
    integration = PROJECT / 'integration/openwrt'
    digest = hashlib.sha256()
    for path in sorted(integration.rglob('*')):
        if path.is_file():
            digest.update(str(path.relative_to(integration)).encode() + b'\0' + path.read_bytes())
    if not a.skip_container:
        subprocess.run(
            docker() + [
                'build', '--platform', 'linux/arm64', '-t', IMAGE,
                '-f', str(PROJECT / 'containers/Dockerfile'), str(PROJECT / 'containers'),
            ],
            check=True,
        )
    tree = OPENWRT
    checkout(a.openwrt_url or lock['upstream'], lock['upstream_commit'], tree)
    head = subprocess.check_output(['git', '-C', str(tree), 'rev-parse', 'HEAD'], text=True).strip()
    if head != lock['upstream_commit']:
        raise SystemExit(f'Expected OpenWrt {lock["upstream_commit"]}, found {head}: {tree}')
    for name in (integration / 'series').read_text().splitlines():
        if not name or name.startswith('#'):
            continue
        patch = integration / 'patches' / name
        applied = subprocess.run(
            ['git', '-C', str(tree), 'apply', '--reverse', '--check', str(patch)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        ).returncode == 0
        if not applied:
            subprocess.run(['git', '-C', str(tree), 'apply', str(patch)], check=True)
    shutil.copytree(integration / 'target/linux/sprd', tree / 'target/linux/sprd', dirs_exist_ok=True)
    (tree / 'feeds.conf').write_text((integration / 'feeds.conf').read_text() + '\nsrc-link sy108 /project/packages\n')
    subprocess.run([sys.executable, str(PROJECT / 'tools/build/kernel-source.py')], check=True)
    run(['sh', '-c', 'test -e dl || ln -s /downloads dl; ./scripts/feeds update -a'])
    run(['./scripts/feeds', 'install', '-a'])
    kernel_head = subprocess.check_output(['git', '-C', str(LINUX), 'rev-parse', 'HEAD'], text=True).strip()
    expected = {
        'upstream_commit': lock['upstream_commit'],
        'integration_sha256': digest.hexdigest(),
        'kernel_commit': kernel_head,
    }
    (tree / '.sy108-integration.json').write_text(json.dumps(expected, indent=2) + '\n')
    print('Prepared fixed sources and feeds.')


if __name__ == '__main__':
    main()
