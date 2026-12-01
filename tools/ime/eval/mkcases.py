import random, re, sys
from pypinyin import lazy_pinyin, Style
from pathlib import Path
src = Path(sys.argv[1]); dst = Path(sys.argv[2])
random.seed(42)
lines = [l.strip() for l in src.read_text(encoding="utf-8").splitlines() if l.strip()]
# 只要纯汉字、8-16 字、不含生僻字的句子
ok = []
for s in lines:
    if not (8 <= len(s) <= 16): continue
    if not re.fullmatch(r"[\u4e00-\u9fff]+", s): continue
    py = lazy_pinyin(s, style=Style.NORMAL, errors="ignore")
    if len(py) != len(s) or any(not p.isalpha() for p in py): continue
    ok.append((s, "".join(py)))
random.shuffle(ok)
ok = ok[:300]
with dst.open("w", encoding="utf-8") as f:
    for s, p in ok:
        f.write(f"{p}\t{s}\n")
print(len(ok), "句 →", dst)
print("样例:", ok[:3])
