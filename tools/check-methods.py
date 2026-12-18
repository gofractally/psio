#!/usr/bin/env python3
"""Compare the four method codecs. Requires C++23, rustc, Node 20+ and (cd js && npm ci).

Run python3 tools/check-methods.py [names.txt ...] from any directory. Extra
files contain one method identifier per line. All build products are temporary.
"""
import argparse
import json
import os
from pathlib import Path
import random
import re
import shlex
import shutil
import string
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "python/src"))
from psio import is_hash_name, method_to_number, number_to_method

# Line protocol: n followed by the exact spelling, or i followed by a decimal
# u64. Report the complete ID and its text. The text of every ID reads back
# as the ID; only zero has the empty text.
CPP = r'''
#include <psio/compress_name.hpp>
#include <iostream>
#include <string>
int main() {
    using namespace psio::detail;
    std::string line;
    while (std::getline(std::cin, line)) {
        auto id = line[0] == 'n' ? method_to_number(line.substr(1)) : std::stoull(line.substr(1));
        auto display = number_to_method(id);
        if (method_to_number(display) != id || display.empty() != (id == 0)) return 1;
        std::cout << id << '\t' << display << '\n';
    }
}
'''
RUST = r'''
mod method_model;
mod method;
fn main() {
    for line in std::io::stdin().lines() {
        let line = line.unwrap();
        let id = match line.strip_prefix('n') {
            Some(name) => method::method_to_number(name),
            None => line[1..].parse().unwrap(),
        };
        let name = method::number_to_method(id);
        assert_eq!(method::method_to_number(&name), id);
        assert_eq!(name.is_empty(), id == 0);
        println!("{}\t{}", id, name);
    }
}
'''
JS = r'''
import { readFileSync } from 'node:fs';
import { methodToNumber, numberToMethod } from './compress-name.js';
for (const line of readFileSync(0, 'utf8').split('\n').slice(0, -1)) {
    const id = line[0] === 'n' ? methodToNumber(line.slice(1)) : BigInt(line.slice(1));
    const name = numberToMethod(id);
    if (methodToNumber(name) !== id || !name !== (id === 0n)) throw Error('round trip failed: ' + line);
    console.log(String(id) + '\t' + name);
}
'''


def cases(files):
    # The checked-in vectors also detect accidental changes shared by all ports.
    fixture = json.loads((ROOT / 'conformance/name-vectors.json').read_text())
    for name, number, decoded, *_ in fixture['names']:
        yield 'n' + name, number + '\t' + decoded
    for number, decoded, _ in fixture['numbers']:
        yield 'i' + number, number + '\t' + decoded

    rng = random.Random(5720)
    words = json.loads((ROOT / 'conformance/method-model.json').read_text())['words']
    names = set(words)
    names.update(''.join(rng.choices(words, k=rng.randint(1, 6))) for _ in range(1024))
    names.update(''.join(rng.choices(string.ascii_letters + string.digits + '_', k=rng.randint(1, 40)))
                 for _ in range(2048))
    names.update(['7Xy2_Qq9abcDef00' * 16, 'a' * 256, 'a' * 257, 'K', 'a' * 255 + '!', '#ffffffffffffffff'])
    # '#' and thirteen base32 digits: accepted for a number that has no name,
    # refused for zero, for a number that has a name, in upper case, past 64
    # bits, at another length, and as the sixteen hex digits of version 1.
    digits = 'abcdefghijklmnopqrstuvwxyz234567'
    names.update(['#aaaaaaaaaaaaa', '#aaaaaaaaaaaab', '#h777777777777', '#H777777777777', '#iaaaaaaaaaaaa',
                  '#p777777777777', '#q777777777777', '#7aaaaaaaaaaaa', '#hpyaaaaaaaaaa', '#hpyaaaaaaaaab',
                  '#aaaaaaaaaaaa1', '#aaaaaaaaaaaa8', '#aaaaaaaaaaab', '#aaaaaaaaaaaaab',
                  '#0000000000000001', '#7fffffffffffffff', '#8000000000000000'])
    names.update('#' + ''.join(rng.choices(digits, k=13)) for _ in range(1024))
    names.update('#' + ''.join(rng.choices(digits + 'A0189_', k=rng.choice([12, 13, 13, 13, 14]))) for _ in range(512))
    names.update(number_to_method(rng.getrandbits(64)) for _ in range(512))
    for word in words:
        number = method_to_number(word)
        names.add('#' + ''.join(digits[number >> shift & 31] for shift in range(60, -1, -5)))
    for path in files:
        extra = set(path.read_text(encoding='utf-8').splitlines()) - {''}
        for name in extra:
            if not re.fullmatch(r'[A-Za-z0-9_]{1,256}', name) or not method_to_number(name):
                raise SystemExit(f'{path}: invalid method name {name!r}')
        hashes = sum(is_hash_name(method_to_number(name)) for name in extra)
        print(f'{path}: {len(extra) - hashes} readable, {hashes} hashed')
        names.update(extra)

    for name in sorted(names):
        yield 'n' + name, None
    for number in [0, 1, 2**63 - 1, 2**63, 2**64 - 1, *(1 << bit for bit in range(64))]:
        yield 'i' + str(number), None
    for _ in range(4096):
        yield 'i' + str(rng.getrandbits(64)), None
        yield 'i' + str(rng.getrandbits(63)), None


def reference(files):
    seen = {}
    for case, golden in cases(files):
        name = case[1:] if case.startswith('n') else None
        number = method_to_number(name) if name is not None else int(case[1:])
        decoded = number_to_method(number)
        if number and name and not name.startswith('#'):
            other = seen.setdefault(number, name.lower())
            if other != name.lower():
                raise SystemExit(f'ID collision at {number}: {other!r}, {name!r}')
            if not is_hash_name(number) and decoded != name.lower():
                raise SystemExit(f'lossy readable ID for {name!r}: {decoded!r}')
        row = str(number) + '\t' + decoded
        if method_to_number(decoded) != number or (not decoded) != (not number):
            raise SystemExit(f'Python round trip failed on {case!r}: {row!r}')
        if golden is not None and row != golden:
            raise SystemExit(f'Python disagrees on {case!r}: expected {golden!r}, got {row!r}')
        yield case, row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('names', type=Path, nargs='*')
    args = parser.parse_args()
    subprocess.run([sys.executable, ROOT / 'tools/method_model.py', '--check'], check=True)
    inputs, expected = zip(*reference(args.names))
    source = ('\n'.join(inputs) + '\n').encode()

    def check(language, command):
        data = subprocess.check_output(command, input=source, cwd=work).decode().splitlines()
        if len(data) != len(expected):
            raise SystemExit(f'{language}: expected {len(expected)} rows, got {len(data)}')
        for case, want, got in zip(inputs, expected, data):
            if got != want:
                raise SystemExit(f'{language} disagrees on {case!r}: expected {want!r}, got {got!r}')

    with tempfile.TemporaryDirectory(prefix='psio-methods-') as tmp:
        work = Path(tmp)
        (work / 'main.cpp').write_text(CPP)
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        subprocess.run([*cxx, '-std=c++23', '-I', ROOT / 'cpp/include', 'main.cpp', '-o', 'cpp'], cwd=work, check=True)
        check('C++', [work / 'cpp'])
        for module in ['method.rs', 'method_model.rs']:
            shutil.copy(ROOT / 'rust/psio/src/compress_name' / module, work)
        (work / 'main.rs').write_text(RUST)
        subprocess.run(['rustc', '--edition=2021', 'main.rs', '-o', 'rust'], cwd=work, check=True)
        check('Rust', [work / 'rust'])
        (work / 'package.json').write_text('{"type":"module"}')
        (work / 'main.js').write_text(JS)
        subprocess.run(['node', 'node_modules/typescript/bin/tsc', '--module', 'Node16', '--target', 'ES2022',
                        '--strict', '--skipLibCheck', '--outDir', work, 'src/compress-name.ts'], cwd=ROOT / 'js', check=True)
        check('JS', ['node', 'main.js'])
    print(f'All four method codecs agree on {len(inputs)} cases')


if __name__ == '__main__':
    main()
