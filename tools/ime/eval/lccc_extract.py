import gzip, json, sys, re
src, dst = sys.argv[1], sys.argv[2]
max_turns = int(sys.argv[3]) if len(sys.argv) > 3 else 0
n = 0
with gzip.open(src, "rt", encoding="utf-8") as f, open(dst, "w", encoding="utf-8") as g:
    for line in f:
        try:
            turns = json.loads(line)
        except Exception:
            continue
        for t in turns:
            # LCCC 把汉字之间用空格分开，先去掉空格还原句子，再按标点切句
            t = re.sub(r"\s+", "", t)
            for s in re.split(r"[。！？!?，,；;：:\n]", t):
                s = s.strip()
                if 4 <= len(s) <= 30:
                    g.write(s + "\n")
                    n += 1
        if max_turns and n >= max_turns:
            break
print(n, "句 →", dst)
