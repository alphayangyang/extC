"""Render a checked benchmark JSON file to standalone, dependency-free SVGs."""
import json
from pathlib import Path
from statistics import median
import sys
from xml.sax.saxutils import escape


def chart(data, key, title, unit, dest):
    langs = list(dict.fromkeys(r['lang'] for r in data))
    cases = list(dict.fromkeys(r['case'] for r in data))
    table = {(r['lang'], r['case']): median(r[key]) for r in data}
    if len(cases) != 4 or len(langs) != 6 or len(table) != 24:
        raise ValueError('expected six implementations and four workloads')
    svg = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 940 408" role="img">',
           f'<title>{title} ({unit})</title>',
           '<rect width="940" height="408" rx="14" fill="#101b2c"/>',
           '<g font-family="system-ui, sans-serif" fill="#f2f7ff">']

    def text(x, y, value, size=16, color='#f2f7ff', align='start'):
        svg.append(f'<text x="{x}" y="{y}" font-size="{size}" fill="{color}" '
                   f'text-anchor="{align}">{escape(value)}</text>')

    text(24, 38, title, 23)
    text(915, 37, unit + '   /   lower is better', 15, '#adc3dd', 'end')
    for i, lang in enumerate(langs):
        text(24, 117 + i*45, lang, 17, '#61e6cd' if lang.startswith('extC') else '#deebff')
    for j, case in enumerate(cases):
        x = 202 + 181*j
        limit = max(table[lang, case] for lang in langs)
        label = 'n = ' + format(int(case), ',') if case.isdigit() else case
        text(x, 76, label, 16, '#adc3dd')
        for i, lang in enumerate(langs):
            y = 117 + i*45
            value = table[lang, case]
            color = '#40d8bc' if lang.startswith('extC') else '#7da7dc'
            width = 160*value/limit
            text(x, y, f'{value:,.2f}', 17)
            for w, fill in [(160, '#263954'), (width, color)]:
                svg.append(f'<rect x="{x}" y="{y+8}" width="{w:.3f}" height="5" '
                           f'rx="2" fill="{fill}"/>')
    text(24, 391, 'Each column has its own linear scale. Compare bars within a column.',
         14, '#adc3dd')
    dest.write_text('\n'.join(svg + ['</g></svg>']) + '\n')


if __name__ == '__main__':
    for arg in sys.argv[1:]:
        path = Path(arg)
        data = json.loads(path.read_text())
        if path.stem == 'comptime':
            chart(data, 'ms', 'Fibonacci · source to executable', 'ms', path.with_suffix('.svg'))
        elif path.stem == 'memory':
            chart(data, 'ms', 'GC v2 · elapsed time', 'ms', path.with_suffix('.svg'))
            chart(data, 'mib', 'GC v2 · peak resident memory', 'MiB', path.with_name('rss.svg'))
        else:
            raise ValueError(path)
