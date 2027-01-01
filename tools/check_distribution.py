"""Verify the public tree, including source archives without Git metadata."""
import argparse
from pathlib import Path
import re
import subprocess

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
history = parser.add_mutually_exclusive_group()
history.add_argument('--all-history', action='store_true',
                     help='inspect every commit reachable from local refs, including roots')
history.add_argument('--since', help='also inspect every new commit since this Git ancestor')
args = parser.parse_args()
private = ('AGENTS.md', 'paper', 'prototype', 'experiments', 'proofs', 'bench', 'notes',
           '.codex', '.codex-attachments', '.agents', '.claude', '.aws', '.env')
internal = ('tests/mir', 'runtime/gc/audit', 'tools/allowlists', 'tools/baselines',
            'tools/data', 'stdlib/inline-c.tsv', 'stdlib/platform-seam.tsv')
errors = []
if (root / '.git').exists():
    entries = {p.split('/')[0] for p in subprocess.check_output(
        ['git', 'ls-files', '-z'], cwd=root, text=True).split('\0')}
else:
    entries = {p.name for p in root.iterdir()}
for name in private:
    if name in entries:
        errors.append(f'Non-distribution path: {name}')
for name in internal:
    if (root / name).exists():
        errors.append(f'Non-distribution path: {name}')
for folder in ('include', 'stdlib', 'assets', 'benchmarks', 'docs', 'src', 'runtime', 'tests', 'examples', 'tools', 'third_party', '.github', '.'):
    files = (root / folder).rglob('*.md') if folder != '.' else root.glob('*.md')
    for file in files:
        for link in re.findall(r'\]\(([^ )]+)', file.read_text(encoding='utf-8')):
            if link.startswith(('https://', 'http://', 'mailto:', '#')):
                continue
            target = (file.parent / link.split('#')[0]).resolve()
            if root not in target.parents or not target.exists():
                errors.append(f'{file.relative_to(root)}: missing local link {link}')
if args.since or args.all_history:
    def git(*cmd):
        return subprocess.check_output(['git', *cmd], cwd=root, text=True).splitlines()
    if git('rev-parse', '--is-shallow-repository') == ['true']:
        raise SystemExit('History checks require a full checkout.')
    if args.all_history:
        commits = git('rev-list', '--all', 'HEAD')
    else:
        git('merge-base', '--is-ancestor', args.since, 'HEAD')
        commits = git('rev-list', args.since + '..HEAD')
    for revision in commits:
        forbidden = git('ls-tree', '--name-only', revision, '--', *private, *internal)
        if forbidden:
            errors.append(f'{revision}: {sorted(forbidden)}')
    print(f'Inspected {len(commits)} commit trees')
if errors:
    raise SystemExit('\n'.join(errors))
print('Public tree and local Markdown links checked')
