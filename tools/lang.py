"""The mod's translations (src/common/lang.h).

  python tools/lang.py extract LANGDIR SOURCE...   writes LANGDIR/strings.txt: every English text the sources show to
                                                   the player, in order of first use, each with where it is used
  python tools/lang.py check LANGDIR [CODE]        per language: lines of strings.txt with no translation, lines that
                                                   are translated but no longer used, and format mistakes
  python tools/lang.py build LANGDIR OUT.cpp NAME  packs LANGDIR/<code>.txt into OUT.cpp as "const LangBlob NAME[]"

What extract takes from a source file:
  tr(L"...")                                  anywhere (adjacent literals are joined, as the compiler does)
  TR(L"...")                                  a text marked for translation where it is written, shown through tr() later
  every literal of a SettingsMenuRow / SettingsMenuChoice table, and the first of settingspage_add_page(L"...",
  settingspage_set_hint_words(L"..." and settingspage_set_title(L"..."  (the page shows these through tr())

A translation file, UTF-8:
  > English text (\\n = line break, \\\\ = backslash, \\s = a space at the start or end)
  = translation
"""
import io
import os
import re
import sys

CODES = ['fr', 'de', 'it', 'es', 'es-419', 'pt-BR', 'pl', 'ru', 'ja', 'ko', 'zh-TW', 'zh-CN']


def literal_at(src, i):
    """A run of adjacent L"..." literals starting at src[i] == 'L'. Returns (text, end) or None."""
    out = []
    j = i
    got = False
    while True:
        k = j
        while k < len(src) and src[k] in ' \t\r\n':
            k += 1
        # a // comment between two pieces
        while src.startswith('//', k):
            k = src.find('\n', k)
            if k < 0:
                k = len(src)
            while k < len(src) and src[k] in ' \t\r\n':
                k += 1
        if not src.startswith('L"', k):
            break
        k += 2
        while k < len(src) and src[k] != '"':
            c = src[k]
            if c == '\\':
                n = src[k + 1]
                if n == 'n':
                    out.append('\n'); k += 2
                elif n == 't':
                    out.append('\t'); k += 2
                elif n == 'x':
                    m = re.match(r'[0-9A-Fa-f]+', src[k + 2:k + 10])
                    out.append(chr(int(m.group(), 16))); k += 2 + len(m.group())
                elif n == 'u':
                    out.append(chr(int(src[k + 2:k + 6], 16))); k += 6
                else:
                    out.append(n); k += 2
            else:
                out.append(c); k += 1
        j = k + 1
        got = True
    return (''.join(out), j) if got else None


def strip_comments(src):
    """Blanks // comments that are not inside a literal (lengths kept, so offsets stay)."""
    out = list(src)
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == '"':
            i += 1
            while i < n and src[i] != '"':
                i += 2 if src[i] == '\\' else 1
            i += 1
        elif c == "'":
            i += 1
            while i < n and src[i] != "'":
                i += 2 if src[i] == '\\' else 1
            i += 1
        elif src.startswith('//', i):
            e = src.find('\n', i)
            e = n if e < 0 else e
            for k in range(i, e):
                out[k] = ' '
            i = e
        else:
            i += 1
    return ''.join(out)


def extract_file(path):
    src = strip_comments(io.open(path, encoding='utf-8', errors='replace').read())
    found = []

    def line(i):
        return src.count('\n', 0, i) + 1

    def take(i):
        r = literal_at(src, i)
        if r and re.search(r'[A-Za-z]', r[0]):
            found.append((r[0], line(i)))
        return r[1] if r else i + 1

    for m in re.finditer(r'\b(?:tr|TR|settingspage_add_page|settingspage_set_hint_words|settingspage_set_title)\(\s*(?=L")', src):
        take(m.end())
    # tr(cond ? L"a" : L"b") and the like: every literal up to the call's closing bracket
    for m in re.finditer(r'\b(?:tr|TR)\(', src):
        depth, i = 1, m.end()
        if src.startswith('L"', i) or re.match(r'\s*L"', src[i:i + 8]):
            continue
        while i < len(src) and depth:
            if src.startswith('L"', i):
                i = take(i)
                continue
            if src[i] == '"':
                i += 1
                while i < len(src) and src[i] != '"':
                    i += 2 if src[i] == '\\' else 1
            elif src[i] == '(':
                depth += 1
            elif src[i] == ')':
                depth -= 1
            i += 1
    for m in re.finditer(r'\bconst\s+SettingsMenu(?:Row|Choice)\s+\w+\[\]\s*=\s*\{', src):
        i = m.end()
        end = src.find('};', i)
        while True:
            k = src.find('L"', i)
            if k < 0 or k > end:
                break
            if src[k - 1].isalnum() or src[k - 1] == '_':
                i = k + 2
                continue
            i = take(k)
            end = max(end, src.find('};', i - 1)) if i > end else end
    return found


def read_pairs(path):
    pairs, key = {}, None
    order = []
    with io.open(path, encoding='utf-8-sig') as f:
        for raw in f:
            s = raw.rstrip('\r\n')
            if s.startswith('> '):
                key = s[2:]
            elif s.startswith('= ') and key is not None:
                if key not in pairs:
                    order.append(key)
                pairs[key] = s[2:]
                key = None
    return pairs, order


def esc(s):
    """A text as a file's line: \\n for a line break, \\\\ for a backslash, and \\s for each space at its start or end
    (pieces of a sentence have them: "Watching\\s" + a name), so that an editor trimming lines loses nothing."""
    s = s.replace('\\', '\\\\').replace('\n', '\\n')
    core = s.strip(' ')
    if not core:
        return '\\s' * len(s)
    lead = len(s) - len(s.lstrip(' '))
    return '\\s' * lead + core + '\\s' * (len(s) - lead - len(core))


def specs(s):
    """printf conversions of a text, in order (%% left out), and its {} holes. A translation's {1} {2} holes count as
    that many {}: they may come in any order."""
    out = [m.group(0) for m in re.finditer(r'%(?!%)[-+#0]*\d*(?:\.\d+)?(?:hh|h|ll|l|I64|z)?[a-zA-Z]', s.replace('%%', ''))]
    # %.0s takes its argument and prints nothing: how a translation drops an English plural's "s"
    out = [c.replace('.0', '') if c in ('%.0s', '%.0ls') else c for c in out]
    holes = len(re.findall(r'\{\}', s))
    numbered = sorted(set(re.findall(r'\{([1-9])\}', s)))
    if numbered and not holes:
        holes = len(numbered) if numbered == [str(i + 1) for i in range(len(numbered))] else -1
    elif numbered:
        holes = -1  # {} and {N} mixed
    return out + ['{}'] * holes if holes >= 0 else out + ['{bad}']


def cmd_extract(langdir, sources):
    seen, where = [], {}
    for path in sources:
        for text, ln in extract_file(path):
            key = esc(text)
            if key not in where:
                where[key] = []
                seen.append(key)
            where[key].append('%s:%d' % (path.replace('\\', '/'), ln))
    os.makedirs(langdir, exist_ok=True)
    with io.open(os.path.join(langdir, 'strings.txt'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# Every English text the mod shows to the player (tools/lang.py extract). Not a translation: the list the\n'
                '# translation files are checked against.\n\n')
        for key in seen:
            f.write('# %s\n> %s\n= %s\n\n' % (', '.join(where[key][:3]), key, key))
    print('%d texts from %d files' % (len(seen), len(sources)))


def cmd_check(langdir, only=None):
    base, order = read_pairs(os.path.join(langdir, 'strings.txt'))
    bad = 0
    for code in ([only] if only else CODES):
        path = os.path.join(langdir, code + '.txt')
        if not os.path.exists(path):
            print('%-7s no file' % code)
            bad += 1
            continue
        pairs, _ = read_pairs(path)
        missing = [k for k in order if k not in pairs]
        unused = [k for k in pairs if k not in base]
        wrong = [k for k in pairs if k in base and sorted(specs(k)) != sorted(specs(pairs[k]))]
        # a different ORDER of conversions would read the wrong arguments
        moved = [k for k in pairs if k in base and k not in wrong and specs(k) != specs(pairs[k])]
        print('%-7s %4d of %d translated; %d missing, %d unused, %d with other conversions, %d with conversions moved'
              % (code, len(order) - len(missing), len(order), len(missing), len(unused), len(wrong), len(moved)))
        for k in (missing if only else missing[:8] if '-v' in sys.argv else []):
            print('    missing: ' + k[:100])
        for k in (unused if only else []):
            print('    unused (not a text of the mod; check the English line was copied exactly): ' + k[:100])
        same = [k for k in order if k in pairs and pairs[k] == k and len(k) > 12 and ' ' in k]
        if only and same:
            print('    %d lines are the same as the English (fine for names; check the others)' % len(same))
        for k in wrong + moved:
            print('    conversions differ: %s\n                     -> %s' % (k[:110], pairs[k][:110]))
        bad += len(missing) + len(wrong) + len(moved)
    return 1 if bad else 0


def cmd_build(langdir, out, name):
    base, order = read_pairs(os.path.join(langdir, 'strings.txt'))
    blobs = []
    for code in CODES:
        path = os.path.join(langdir, code + '.txt')
        if not os.path.exists(path):
            continue
        pairs, _ = read_pairs(path)
        text = ''.join('> %s\n= %s\n' % (k, pairs[k]) for k in order
                       if k in pairs and pairs[k] != k and specs(k) == specs(pairs[k]))
        blobs.append((code, text.encode('utf-8')))
    with io.open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('// Made by tools/lang.py build from %s/<code>.txt: do not edit.\n#include "lang.h"\n\nnamespace {\n\n'
                % langdir.replace('\\', '/').rstrip('/').split('/')[-1])
        for i, (code, data) in enumerate(blobs):
            f.write('const unsigned char k%d[] = {' % i)
            for at in range(0, len(data), 40):
                f.write('\n    ' + ','.join(str(b) for b in data[at:at + 40]) + ',')
            f.write('0};\n\n')
        f.write('}  // namespace\n\nextern const LangBlob %s[];\nconst LangBlob %s[] = {\n' % (name, name))
        for i, (code, data) in enumerate(blobs):
            f.write('    {"%s", k%d, %du},\n' % (code, i, len(data)))
        f.write('    {nullptr, nullptr, 0u},\n};\n')
    print('%s: %s' % (out, ', '.join('%s %d KB' % (c, len(d) // 1024) for c, d in blobs) or 'no languages yet'))


def main():
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] == 'extract':
        cmd_extract(a[1], a[2:])
    elif len(a) >= 2 and a[0] == 'check':
        sys.exit(cmd_check(a[1], a[2] if len(a) > 2 and not a[2].startswith('-') else None))
    elif len(a) == 4 and a[0] == 'build':
        cmd_build(a[1], a[2], a[3])
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
