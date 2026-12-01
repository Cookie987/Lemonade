#!/usr/bin/env python3
"""用 cases300.tsv 评测词库的整句正确率。

用法：python tools/ime/eval/eval.py dict-a.bin [dict-b.bin ...]
输出每个词库的整句正确率、字级准确率、首字/首2字正确率和耗时。
"""
import difflib
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ime_dict as m  # noqa: E402

CASES = [l.split("\t") for l in
         (Path(__file__).parent / "cases300.tsv").read_text(encoding="utf-8").splitlines() if l]


def main(paths):
    for p in paths:
        d = m.Dict(Path(p).read_bytes())
        dec = m.Decoder(d)
        exact = c1 = c2 = char_ok = char_tot = 0
        errs = []
        t = time.time()
        for py, s in CASES:
            got = dec.decode(py)
            if got == s:
                exact += 1
            elif len(errs) < 6:
                errs.append(f"{s} → {got}")
            c1 += got[:1] == s[:1]
            c2 += got[:2] == s[:2]
            sm = difflib.SequenceMatcher(None, s, got)
            char_ok += sum(b.size for b in sm.get_matching_blocks())
            char_tot += len(s)
        n = len(CASES)
        ms = (time.time() - t) / n * 1000
        print(f"== {Path(p).name}: {d.word_count} 词，{len(d.bigram)} 对 bigram，{Path(p).stat().st_size/1024:.0f} KB")
        print(f"   整句 {exact}/{n} = {exact/n*100:.0f}%   字级 {char_ok/char_tot*100:.0f}%   "
              f"首字 {c1/n*100:.0f}%   首2字 {c2/n*100:.0f}%   {ms:.1f} ms/句")
        for e in errs:
            print("     ", e)


if __name__ == "__main__":
    main(sys.argv[1:])
