# 拼音词库工具（`tools/ime/`）

`dict.bin` 生成器 + 参考解码器 + 评测集。格式规范、架构和实测结论见
`docs/ime-pinyin-improvement.md`。数据来源与许可证见 `NOTICE.md`。

## 文件

| 文件 | 作用 |
| --- | --- |
| `ime_dict.py` | 生成器（`build`）、读取/查询（`Dict`）、参考解码器（`Decoder`）、bigram 训练 |
| `seed_corpus.txt` | 200 句手写口语例句，仅用于早期自测 |
| `NOTICE.md` | 数据来源、许可证、修改说明（**分发词库前必读**） |
| `eval/cases300.tsv` | LCCC test 抽取的 300 句评测集 |
| `eval/eval.py` | 评测脚本：整句 / 字级 / 首字正确率 |
| `eval/lccc_extract.py` | 从 LCCC jsonl.gz 抽句子 |
| `eval/seg.py` | jieba 分词 |
| `eval/mkcases.py` | 汉字句 → 拼音评测集 |

依赖：Python 3.10+，`pypinyin`（注音）、`jieba`（分词，仅训练 bigram 时需要）。

## 工作流

```bash
# 0. 自测：格式 + 解码算法
python tools/ime/ime_dict.py selftest

# 1. 准备数据（一次性）
#    rime-ice：https://github.com/iDvel/rime-ice → cn_dicts/base.dict.yaml, 8105.dict.yaml
#    LCCC：    https://huggingface.co/datasets/silver/lccc → lccc_base_train.jsonl.gz
python tools/ime/eval/lccc_extract.py lccc_base_train.jsonl.gz corpus.txt 1000000
python tools/ime/eval/seg.py corpus.txt corpus_seg.txt

# 2. 生成词库（概率质量 base:0.85 / 8105:0.15；bigram 取 count≥20）
python tools/ime/ime_dict.py build \
  --yaml base.dict.yaml:0.85 --yaml 8105.dict.yaml:0.15 \
  --limit 30000 \
  --corpus corpus_seg.txt --bigram-top 0 --bigram-min-count 20 \
  --out dict-30k.bin

# 3. 评测
python tools/ime/eval/eval.py dict-30k.bin

# 4. 单句调试
python tools/ime/ime_dict.py decode --dict dict-30k.bin --input jintiantianqihenhao
```

## `--yaml` 的 `:质量[,autopy]` 后缀

- `0.85`：该词表在合并时占的概率质量。不同词表权重尺度差几个数量级
  （8105 字表最大 7700 万，base 词表中位数 550），直接合并会让单字压倒词。
- `autopy`：词表无注音（只有 `词<TAB>词频`）时用 pypinyin 自动注音，如 rime-ice 的
  `tencent.dict.yaml`。多音字会注错一部分，实测对正确率零贡献，**不建议**。

## 当前基准（300 句）

| 配置 | 整句 | 字级 | 首字 | 体积 |
| --- | --- | --- | --- | --- |
| 30k + bigram(count≥20) | 28% | 80% | 87% | 536 KB |
| 50k + bigram(count≥5) | 35% | 84% | 89% | 1158 KB |

整句正确率的天花板在 n-gram 稀疏（「几口人」「在哪」在百万句里只出现 0-3 次），
**首字 87-89% 才是用户体感的核心指标**。改权重或换词库后跑 `eval.py` 对比。
