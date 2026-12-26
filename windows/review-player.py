"""Compare a Windows player ZIP to the S4 inventory. Never extract or execute members."""

import argparse
import hashlib
from pathlib import Path
import re
import stat
import zipfile


ROOT = Path(__file__).resolve().parents[1]
VERSION = (ROOT / 'VERSION').read_bytes()
GAME = 'SnowboardKids2Recompiled.exe'


def sha256(stream):
    digest = hashlib.sha256()
    for block in iter(lambda: stream.read(1024 * 1024), b''):
        digest.update(block)
    return digest.hexdigest()


def expected_files(exe_sha256):
    pins = ROOT / 'snap' / 'windows-s4-runtime.sha256'
    files = {}
    for line in pins.read_text(encoding='ascii').splitlines():
        digest, name = line.split('  ', 1)
        files[name] = digest
    files[GAME] = exe_sha256
    files['VERSION'] = hashlib.sha256(VERSION).hexdigest()
    files['LICENSE'] = hashlib.sha256((ROOT / 'tree' / 'LICENSE').read_bytes()).hexdigest()
    defaults = ROOT / 'windows' / 'player-defaults' / 'netplay-defaults.json'
    files['netplay-defaults.json'] = hashlib.sha256(defaults.read_bytes()).hexdigest()
    files['README.txt'] = hashlib.sha256((defaults.parent / 'README.txt').read_bytes()).hexdigest()
    files['SDL2-COPYING.txt'] = 'ae4df3759a726538607b84c00ab8f8a5567d9f38ad5397486eb9b5c5f626caef'
    return files


def review(archive, expected):
    directories = {parent.as_posix() + '/' for name in expected
                   for parent in Path(name).parents if parent != Path('.')}
    seen = set()
    for item in archive.infolist():
        name = item.orig_filename
        if name in seen:
            raise ValueError(f'duplicate ZIP entry: {name!r}')
        seen.add(name)
        kind = stat.S_IFMT(item.external_attr >> 16)
        if name in directories and not item.file_size and kind in (0, stat.S_IFDIR):
            continue
        if name not in expected or kind not in (0, stat.S_IFREG):
            raise ValueError(f'unexpected player package entry: {name!r}')
        with archive.open(item) as member:
            if sha256(member) != expected[name]:
                raise ValueError(f'SHA-256 mismatch: {name}')
    missing = expected.keys() - seen
    if missing:
        raise ValueError('missing player files: ' + ', '.join(sorted(missing)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', action='version', version=VERSION.decode('ascii').strip())
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--exe-sha256', required=True, help='SHA-256 from the reviewed, signed build receipt')
    args = parser.parse_args()
    if not re.fullmatch('[0-9a-fA-F]{64}', args.exe_sha256):
        parser.error('expected an executable SHA-256 with 64 hexadecimal digits')
    expected = expected_files(args.exe_sha256.lower())
    try:
        with args.candidate.open('rb') as stream:
            with zipfile.ZipFile(stream) as archive:
                review(archive, expected)
            stream.seek(0)
            archive_hash = sha256(stream)
    except (OSError, ValueError, RuntimeError, zipfile.BadZipFile) as error:
        parser.error(str(error))
    for name in sorted(expected):
        print(f'{expected[name]}  {name}')
    print(f'{archive_hash}  {args.candidate.name}')


if __name__ == '__main__':
    main()
