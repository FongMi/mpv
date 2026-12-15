#!/usr/bin/env python3
"""Expose the production hardware plane copy to the Vulkan GPU fixture."""

import argparse
from pathlib import Path
import re


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--generate', type=Path, required=True)
    args = parser.parse_args()
    source = args.source.read_text(encoding='utf-8')
    functions = []
    for name in ('can_blit_hwdec_plane', 'find_unorm_snapshot_format',
                 'copy_hwdec_plane'):
        match = re.search(r'^static \w+ ' + name + r'\(.*?^}', source, re.M | re.S)
        if not match:
            raise ValueError(f'Missing production {name}')
        functions.append(match.group())
    args.generate.write_text('\n\n'.join(functions) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
