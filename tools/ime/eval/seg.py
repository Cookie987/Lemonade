import jieba, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, encoding="utf-8") as f, open(dst, "w", encoding="utf-8") as g:
    for line in f:
        words = [w.strip() for w in jieba.cut(line.strip()) if w.strip() and not w.isspace()]
        g.write(" ".join(words) + "\n")
