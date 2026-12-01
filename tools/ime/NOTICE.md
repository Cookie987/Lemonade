# 拼音词库数据来源与许可声明

本目录（`tools/ime/`）下的 `ime_dict.py` 生成的词库文件（`dict.bin`），以及随
LemonadeOS 以 `lib` 包形式分发的词库，使用了以下第三方数据。本文件说明每份数据
的来源、许可证和我们做的修改，满足相应许可证的署名与「对应源码」要求。

## 1. 雾凇拼音（rime-ice）词库

| 项目 | 内容 |
| --- | --- |
| 来源 | <https://github.com/iDvel/rime-ice> |
| 作者 | Dvel（iDvel）及社区贡献者 |
| 使用文件 | `cn_dicts/base.dict.yaml`（基础词库）、`cn_dicts/8105.dict.yaml`（通用规范汉字表）、`cn_dicts/tencent.dict.yaml`（腾讯扩展词库） |
| 许可证 | **GPL-3.0-only**（见 rime-ice 仓库 `LICENSE` 与 README「许可证」一节） |

### 我们做的修改

- 解析 yaml 中的 `词<TAB>拼音<TAB>词频` 行，**不使用** rime-ice 的方案（schema）、
  lua 脚本或 OpenCC 配置；
- 多份词表按「概率质量」归一化合并（`base:0.85 / 8105:0.15` 等比例在命令行指定），
  同 (词, 拼音) 去重；
- 按合并后权重截断到 N 条（20k / 30k / 50k 三档）；
- 权重由词频线性值改为归一化 log 概率并量化为 i8（Q4.4）；
- 拼音键、字表按本项目自定义二进制格式（`LIMD`）重排、前向编码。

这些修改构成 rime-ice 词库的「修改版本」，**修改后的词库整体仍按 GPL-3.0-only
分发**，与 LemonadeOS 固件（C++ 部分 GPLv3）兼容。

### 义务履行

- **对应源码**：生成脚本 `tools/ime/ime_dict.py` 随本仓库公开；上游 yaml 可从
  rime-ice 仓库按上表路径获取。任何分发 `dict.bin` 的包都应同时提供（或链接到）
  这两者，不能只发二进制。
- **许可证副本**：词库 `lib` 包内附 GPLv3 全文（`LICENSE`）与本文件（`NOTICE`）。
- **不得追加限制**：词库包不得附加「禁止商用」「禁止再分发」等与 GPLv3 冲突的条款。
- **商店索引**：该包的 `license` 字段应标注 `GPL-3.0-only`。

### 关于 `tencent.dict.yaml`

该文件是 rime-ice 从第三方（腾讯 AI Lab 词向量数据）整理的扩展词库，rime-ice
以 GPL-3.0 收录。其上游权利状态不如 `base` / `ext`（作者手校部分）清晰。
本项目**默认构建不使用** `tencent`；若用户显式通过 `--yaml tencent.dict.yaml:...`
加入，分发前需自行评估。

## 2. LCCC 对话语料（bigram 训练）

| 项目 | 内容 |
| --- | --- |
| 来源 | <https://github.com/thu-coai/CDial-GPT>（数据托管于 HuggingFace `silver/lccc`） |
| 作者 | 清华大学 CoAI 小组 |
| 论文 | Li et al., *A Large-Scale Chinese Short-Text Conversation Dataset*, arXiv:2008.03946 |
| 许可证 | **MIT**（见 CDial-GPT 仓库 `LICENSE`） |

### 用途与修改

- 仅用于**统计二元词对频率**（`train_bigram`），统计结果以 `(prev_word_id, next_word_id, bonus)`
  三元组形式烘焙进 `dict.bin`；
- 语料文本本身**不分发**、不进入词库文件；
- 处理流程：去空格还原句子 → 按标点切句（4-30 字）→ jieba 分词 → 统计相邻词对。
- `eval/cases300.tsv`（评测集）从 LCCC **test** 切分随机抽取 300 句（8-16 字纯汉字），
  用 pypinyin 注音后以 `拼音<TAB>原句` 形式保存。它在仓库里是 MIT 许可的派生数据，
  只用于回归评测，不参与训练。

## 3. 工具依赖（仅生成期，不随词库分发）

| 工具 | 用途 | 许可证 |
| --- | --- | --- |
| [jieba](https://github.com/fxsjy/jieba) | 语料分词 | MIT |
| [pypinyin](https://github.com/mozillazg/pypinyin) | 评测集生成（汉字→拼音） | MIT |

## 4. 本目录下的其他文件

| 文件 | 说明 | 许可证 |
| --- | --- | --- |
| `ime_dict.py` | 生成器 + 参考解码器 | GPLv3（随仓库） |
| `seed_corpus.txt` | 200 句手写口语例句，仅用于早期自测 | 随仓库 |

---

生成日期与所用上游版本请记录在词库包的 `manifest.json` 或 `NOTICE` 中，
以便追溯到具体的 rime-ice commit。
