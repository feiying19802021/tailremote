import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, existsSync, statSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const read = (p) => readFileSync(join(root, p), 'utf8');

const pin = JSON.parse(read('shared/easytier/version.json'));

// The overlay binaries are pinned, hash-verified, and staged by the fetch scripts.
// These invariants keep a version bump from silently shipping an unhashed binary or
// dropping one of the build legs.
test('EasyTier pin pins one version for every shipped target', () => {
  assert.match(pin.version, /^\d+\.\d+\.\d+$/, 'pin version must be a release version');
  const targets = Object.keys(pin.targets ?? {});
  for (const target of ['macos-aarch64', 'macos-x86_64', 'windows-x86_64']) {
    assert.ok(targets.includes(target), `pin is missing the ${target} target`);
  }
});

test('Every EasyTier asset is versioned, hashed, and lists its members', () => {
  for (const [target, entry] of Object.entries(pin.targets)) {
    assert.equal(entry.asset, `easytier-${target}-v${pin.version}.zip`, `${target}: asset name must track the pinned version`);
    assert.equal(
      entry.url,
      `https://github.com/EasyTier/EasyTier/releases/download/v${pin.version}/${entry.asset}`,
      `${target}: url must point at the pinned release tag`,
    );
    assert.match(entry.sha256, /^[0-9a-f]{64}$/, `${target}: sha256 must be a filled-in 64-hex digest`);
    assert.ok(Array.isArray(entry.files) && entry.files.length > 0, `${target}: files list must not be empty`);
    for (const member of entry.files) {
      assert.ok(member.startsWith(`easytier-${target}/`), `${target}: member ${member} must live under the archive dir`);
    }
  }
});

test('EasyTier pin ships the node + CLI binaries and Windows TUN drivers only', () => {
  const macExpected = ['easytier-cli', 'easytier-core'];
  for (const target of ['macos-aarch64', 'macos-x86_64']) {
    const names = pin.targets[target].files.map((f) => f.split('/').pop()).sort();
    assert.deepEqual(names, macExpected, `${target}: unexpected EasyTier files staged on macOS`);
  }
  const winNames = pin.targets['windows-x86_64'].files.map((f) => f.split('/').pop());
  assert.ok(winNames.includes('easytier-core.exe'), 'windows: easytier-core.exe must ship');
  assert.ok(winNames.includes('easytier-cli.exe'), 'windows: easytier-cli.exe must ship');
  // TUN creation on Windows needs the virtual-NIC drivers next to the binary.
  for (const driver of ['wintun.dll', 'Packet.dll', 'WinDivert64.sys']) {
    assert.ok(winNames.includes(driver), `windows: ${driver} must ship for TUN to come up`);
  }
  assert.ok(
    !winNames.some((n) => n.startsWith('easytier-web')),
    'windows: the config-server/console binaries are not shipped to hosts',
  );
});

test('Fetch scripts exist and are referenced by both platform builds', () => {
  for (const script of ['scripts/easytier/fetch.sh', 'scripts/easytier/fetch.ps1']) {
    assert.ok(existsSync(join(root, script)), `${script} is missing`);
    assert.ok(statSync(join(root, script)).mode & 0o111, `${script} must be executable`);
    const body = read(script);
    assert.ok(body.includes('shared/easytier/version.json') || body.includes("shared\\easytier\\version.json"), `${script} must read the pin`);
    assert.match(body, /sha256/i, `${script} must verify the asset hash`);
  }
  const macBuild = read('macos/build.sh');
  assert.match(macBuild, /scripts\/easytier\/fetch\.sh --target/, 'macOS build must stage the pinned EasyTier binaries');
  assert.match(macBuild, /Contents\/Resources\/EasyTier/, 'macOS build must stage EasyTier inside the app bundle');
  assert.match(read('windows/build.ps1'), /scripts\\easytier\\fetch\.ps1/, 'Windows build must stage the pinned EasyTier binaries');
});

test('Release gates check the bundled EasyTier and account for it in the size ledger', () => {
  const macRelease = read('macos/release.sh');
  assert.match(macRelease, /Resources\/EasyTier/, 'macOS release must locate the staged EasyTier dir');
  assert.match(macRelease, /easytier-core/, 'macOS release must gate on the staged node binary');
  assert.match(macRelease, /EasyTier \(bundled\)/, 'macOS size ledger must report the bundled EasyTier bytes');

  const winRelease = read('windows/release.ps1');
  assert.match(winRelease, /shared\\easytier\\version\.json/, 'Windows release must read the pin to stage/sign EasyTier');
  assert.match(winRelease, /EasyTier \(bundled\)/, 'Windows size ledger must report the bundled EasyTier bytes');

  const workflows = read('.github/workflows/release.yml');
  assert.match(workflows, /Bundled EasyTier/, 'release summaries must show the bundled EasyTier size');
});
