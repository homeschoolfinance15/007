"""Remove token-paste operators (##) next to punctuation in macro bodies.

The N64 compiler's preprocessor quietly accepts pastes like `& ## NAME` or
`( ## NAME ## )`; GCC rejects them because the result isn't a single token.
Dropping the ## there yields the same token sequence on both compilers.
"""
import re, sys
PUNCT = r'[&(),;{}\[\]*+\-]'
for path in sys.argv[1:]:
    s = open(path).read()
    n0 = s
    # punctuation ## x   and   x ## punctuation
    s = re.sub(r'(' + PUNCT + r')\s*##\s*', r'\1 ', s)
    s = re.sub(r'\s*##\s*(' + PUNCT + r')', r' \1', s)
    if s != n0:
        open(path, 'w').write(s)
        print(f"{path}: {sum(1 for _ in re.finditer('##', n0)) - sum(1 for _ in re.finditer('##', s))} pastes removed")
