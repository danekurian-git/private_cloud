# SPDX-License-Identifier: GPL-2.0-or-later
"""Check load-time DLL imports for the x64 desktop build, without running it."""

import argparse
from functools import cache
import os
from pathlib import Path

import pefile


@cache
def inspect_binary(path):
    with pefile.PE(str(path), fast_load=True) as binary:
        if binary.FILE_HEADER.Machine != 0x8664:
            raise ValueError(f'Expected an x64 binary: {path}')
        # Delay imports are optional at startup. The installer checks their presence.
        # Large Qt libraries export more than pefile's default 8,192 symbols.
        binary.max_symbol_exports = 65536
        binary.parse_data_directories(directories=[
            pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IMPORT'],
            pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXPORT'],
        ])
        imports = [
            (entry.dll.decode('ascii'), [symbol.name or symbol.ordinal for symbol in entry.imports])
            for entry in getattr(binary, 'DIRECTORY_ENTRY_IMPORT', ())
        ]
        exports = set()
        if hasattr(binary, 'DIRECTORY_ENTRY_EXPORT'):
            for symbol in binary.DIRECTORY_ENTRY_EXPORT.symbols:
                exports.update((symbol.name, symbol.ordinal))
        return imports, exports


def check(application, names, dependencies, system):
    pending = [application / name for name in names]
    checked = set()
    failures = []
    while pending:
        path = pending.pop()
        if path in checked:
            continue
        checked.add(path)
        imports, _ = inspect_binary(path)
        for name, symbols in imports:
            if Path(name).name != name:
                raise ValueError(f'Invalid dependency in {path.name}: {name}')
            if name.lower().startswith(('api-ms-win-', 'ext-ms-win-')):
                continue
            # For a normal test process System32 precedes the Craft directory on PATH.
            target = next((root / name for root in (application, system, dependencies)
                           if root and (root / name).is_file()), None)
            if target is None:
                failures.append(f'{path.name} requires missing {name}')
                continue
            if target.parent != system:
                pending.append(target)
            _, exports = inspect_binary(target)
            missing = [symbol for symbol in symbols if symbol not in exports]
            if missing:
                failures.append(f'{path.name} requires {len(missing)} missing exports from {target}: {missing[:5]}')
    if failures:
        raise RuntimeError('Incompatible runtime:\n' + '\n'.join(failures))
    print(f'Checked startup imports of {len(checked)} application and third-party binaries.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('application', type=Path)
    parser.add_argument('names', nargs='+')
    parser.add_argument('--dependencies', type=Path)
    options = parser.parse_args()
    check(options.application.resolve(), options.names, options.dependencies, Path(os.environ['SystemRoot']) / 'System32')
