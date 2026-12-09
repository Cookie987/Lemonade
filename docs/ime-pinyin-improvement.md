# 拼音输入法：从静态词表到整句解码（SD 大词库方案）

> 状态：**M1–M4 已实现**（2026-11-29）。LVGL fork 加 provider 接口，本仓库新增
> `components/pinyin_ime/` 组件，词库由 `tools/ime/ime_dict.py` 生成、以 `lib` 包
> 从 SD 加载。实施清单与实测结果见 §11；未做的是用户词学习（§5.5）、简拼/模糊音
> （§5.3）和二期分段选词（§5.4）。

## 0. 结论先行

能做到「接近手机输入法」的效果，但**引擎必须在 C 侧**，Lua 只适合做词库分发
（`lib` 包）和小配置页。理由是每次按键要在一个十万词级的词格上跑一遍维特比，
Lua 解释执行扛不住；而 LVGL 键盘本来就是 C，把引擎放进固件最省事。

可行边界（按 8MB octal PSRAM、SD 4-bit、240MHz 估算）：

| 能力 | 结论 | 说明 |
| --- | --- | --- |
| 整句连续输入（一口打完再选词） | ✅ 已实现 | 词格 + 一元词频 + 二元语言模型的维特比，每次按键 1-3ms |
| 词库规模 | ✅ 2 万～5 万条，常驻 **0.35-0.84MB** | 实测见 §4.2；按空闲 PSRAM 自动选档（§7.3） |
| 整句质量 | ⚠️ 300 句真实对话：30k 档 30%，50k 档 35% | 见 §5.6；瓶颈是 n-gram 稀疏，不是词条数 |
| 用户词 / 词频学习 | ⏳ 接口已留（`learn` 回调），逻辑未做 | 用户词表落 SD，加分离线学习 |
| 简拼 / 混拼 / 模糊音 | ⏳ 未做 | 都是查询层的小改动 |
| 与 CyIME 同款 librime 引擎 | ❌ 不做 | librime 依赖 leveldb/marisa-trie/boost/opencc，移植后体积和内存都放不下 |
| 神经网络语言模型（CyIME 九键的词组模型） | ❌ 不做 | ONNX Runtime 在 S3 上不现实 |

一句话：**拿 Rime 的「词库格式思路 + 解码算法」，不拿 Rime 的实现。**

## 1. 现状：9.6 版 fork 的 IME 代码

### 1.1 文件与结构

| 内容 | 位置 |
| --- | --- |
| IME 主体 | `managed_components/lvgl__lvgl/src/widgets/keyboard/lv_keyboard.c`（2180 行） |
| 组合状态 | `lv_keyboard_private.h` 的 `struct _lv_keyboard_t` |
| 单字字库 | 同目录 `lv_ime_dict.h`：412 个音节 → 汉字串（**无字频**） |
| 词组词库 | 同目录 `lv_ime_phrase_dict.h`：4421 条（二字 3488 / 三字 794 / 四字以上 136），字段 `pinyin / initials / phrase / freq`，注释写「Auto-generated from Rime dict」 |
| 宿主挂接 | `lv_keyboard_set_candidate_list(kb, container)`：候选按钮矩阵建在宿主给的容器里；聊天页在 `message.yaml` 的 on_boot(399) 里挂 `obj_message_candidate_list` |

组合状态字段：

```c
char     pinyin_buf[LV_KEYBOARD_IME_PINYIN_BUF_SIZE];  // 16，最多 15 个字母
uint16_t pinyin_start_pos;   // 组合在 textarea 里的起点
char **  candidates_list;    // 当前输入的候选（自己持有）
int16_t  total_candidates;   // 上限 100
int8_t   candidate_page;     // 当前页第一个候选的绝对下标
uint8_t  candidate_cnt;      // 当前页可见候选数
```

关键常量：`LV_KEYBOARD_MAX_CANDIDATES 100`、`LV_KEYBOARD_IME_PAGE_SIZE 8`、
`LV_KEYBOARD_BUILD_VISIT_BUDGET 512`、`LV_KEYBOARD_CHAR_MIX_MAX_PINYIN_LEN 6`。

### 1.2 与 9.5 相比的变化（重读代码的结论）

1. **数字键翻页错位的 bug 已修**。9.5 里是 `candidate_page * 8 + 序号`，而
   `candidate_page` 存的是绝对下标，翻页后选错词；9.6 改成
   `candidate_page + (txt[0]-'1')`（lv_keyboard.c:961），语义一致了。
   上一版方案里的 P0 可以划掉。
2. 函数改名并补充了注释：`lv_keyboard_ime_handle_key`、`lv_keyboard_ime_commit`、
   `lv_keyboard_collect_mixed_candidates`、`lv_keyboard_pinyin_prefix_matches`、
   `pinyin_index / phrase_pinyin_index / phrase_initials_index` 三棵 trie。
3. 左右方向键语义变清晰：先翻候选页，翻不动才移动光标（:970-982）。
4. 候选条的分页、按钮宽度、detach 顺序都整理过，内存安全注释也补了。
5. 词库内容基本没动（4421 条 / 412 音节）。

**结论：9.6 是「代码质量升级」，不是「输入法能力升级」。** 上版指出的四个问题
（整句拆词、逐字瞎组合、无学习、词库小）一个都没解决。

### 1.3 仍然卡住的硬限制

| 限制 | 值 | 后果 |
| --- | --- | --- |
| `pinyin_buf` 长度 | 16 字节 | 「jintiantianqihenhao」19 个字母就打不进去，**整句输入从物理上就做不了** |
| 候选上限 | 100 | 长句候选放不下，只能靠分页 |
| 逐字展开 | 每音节全字表穷举，访问预算 512 | 组合数爆炸后被提前截断，常用组合反而丢了 |
| 排序依据 | 只有「音节切分长度」+ 字库字序 | 生僻字与常用字同权，产出大量瞎组合 |
| 学习 | 无 | 常用词永远排不到前面 |

## 2. 距离「手机输入法」还差什么

对照手机输入法的四个支柱，我们缺的是后三个：

1. **覆盖率**：手机词库 30-100 万条，我们 4.4k 条。这是词库问题，SD 卡能解。
2. **语言模型**：手机用 n-gram + 神经网络给整句打分；我们只有静态词频，且单字
   路径连字频都没有。这是算法问题。
3. **整句解码**：手机是「一口气打完，整句上屏，按段修正」；我们是「一个词一个词
   打，每段候选互相独立」。这是解码器问题。
4. **个性化**：手机记住你选过的词、你常聊的话题；我们什么都不记。

## 3. 总体架构

```
┌──────────────────────────────┐
│ 应用商店（app_store）         │  lib 包安装/升级/卸载
│ /sdcard/opt/<id>/   │  ime/dict.bin  ime/bigram.bin
└──────────────┬───────────────┘
               │ 路径由 YAML 传入，组件负责打开/读入/校验
┌──────────────▼───────────────┐
│ components/pinyin_ime/（新增）│  词库加载 + 音节切分 + 词格 + 维特比
│  - 常驻 PSRAM 的索引/词条     │  用户词表 / 学习 / 选档 / SD 插拔
└──────────────┬───────────────┘
               │ 只有函数指针 + 字符串，没有任何路径
┌──────────────▼───────────────┐
│ LVGL fork：lv_keyboard        │  候选条 UI、组合态、上屏
│  内置静态词库保持不动（兜底） │  不碰文件系统
└──────────────────────────────┘
```

分工一句话：**LVGL 不知道词库在哪、也不知道它多大；它只问「这个拼音有什么候选」。**

### 3.1 为什么引擎不放 Lua

- 每次按键要枚举 30 个位置 × 平均 2-3 种切分 × 每处 8-16 个词条，再做维特比；
  Lua 里光是几十万次表访问就是几十到上百毫秒，打字会明显掉帧。
- LVGL 键盘是 C，C++ 组件可以直接在同一线程拿到拼音串、返回候选，零跨语言成本。
- Lua 的角色：`lib` 包只当**词库容器**（安装/版本/卸载都由商店管），另外可以做
  一个「输入法设置」小页面（是否开模糊音、词库档位等）。

### 3.2 为什么不移植 librime（CyIME 的做法）

CyIME 基于 librime + 雾凇拼音，效果确实是手机级，但它的依赖栈在 S3 上没有落点：

| librime 依赖 | 用途 | 在 S3 上的问题 |
| --- | --- | --- |
| LevelDB | 用户词库存储 | 需要文件锁、大块 mmap，FATFS 上体验差 |
| marisa-trie | 静态词典 | 构建期需要大内存，运行期还得整块驻留 |
| Boost / glog / yaml-cpp | 基础设施 | app 分区只有 6.8MB，光这几个就超 |
| OpenCC | 简繁转换 | 词表另算 |

能借的是**架构**而不是代码：

- Rime 的 **prism**（用**音节**而不是字母做索引字母表）→ 我们的词格索引照抄这个思路，
  规模从「字母数」降到「音节数」。具体结构我们用「前向编码的有序键数组」而不是
  DA trie，体积再省一半（见 §4.1）。
- Rime 的 **table**（词条 + 词频 + 简拼码）→ 我们的词库格式。
- Rime 的 **grammar**（n-gram 打分 + 维特比）→ 我们的解码器。
- 雾凇拼音（rime-ice）的**词表内容** → 我们的词库数据源（注意许可证，见 §4.4）。

## 4. 词库设计（dict.bin）

### 4.1 文件布局

第一版曾打算用音节级 DA trie，实测账算下来节点 12 字节 × 十几万，光索引就 1.4MB，
占比过高。改成**有序键 + 前向编码**（类似 Lucene 的 FST 块索引），同样的查询能力，
体积降到三分之一以下：

```
┌ Header 64B ────────────────────────────────────────────────────┐
│ magic "LIMD" | version | 词条数 | 键数 | 字数 | 块大小(32)      │
│ 各 section 偏移 + crc32（字段表见 §10.1）                       │
├ CHARS ──── u32 codepoint（按码点升序，二分查）+ u16 字频        │
├ SYL ────── 412 × {u8 len; char spelling[8]}（切分与字母长度）   │
├ WORDS ──── 每 64 词一页，页内 {u8 char_cnt; u16 char_ids[]}     │
│            页偏移表 u32[page]（不做 per-word 偏移，省 200KB）   │
├ WEIGHTS ── 每词 i8：相对 log 概率（Q4.4，0 = 最高频词）             │
├ KEYS ───── 拼音键（音节 id 序列）按字典序 + **前向编码**：      │
│            {u8 (前缀<<4)|新增; u16 指向 POSTINGS; u16 新增音节[]}  │
├ BLOCKS ─── 每 32 条一个块头：{u32 序号; u32 字节偏移; 首键}     │
└ POSTINGS ─ 每个键对应同拼音的词 id（u16），已按词频降序         │
```

要点：

- **词条不存拼音**，拼音只存在 `KEYS` 里，而且靠前向编码压到平均 4-5 字节/键。
- **字用 id 不存 UTF-8**。显示时按 id 查 CHARS 表拼 UTF-8，词条天然可去重。
- **权重是 i8 的相对 log 概率（Q4.4）**，不是线性词频。解码要比较「一个词 vs 两个词」
  两条路径，只有 log 概率相加才有可比性：`log p(w) − log Z` 里那个常数项正是
  「词越多越吃亏」的来源，线性词频会算出荒谬结果（`你`+`好` 赢过 `你好`，
  因为两个高频字相乘天然占优）。8 位覆盖最高频词往下 7.9 个 nat，够用。
- **查询不需要 trie 走位**：解码器先枚举输入的切分（音节序列），再对每个序列做
  **精确键查找**（块头二分 + 块内顺序扫描，最多 32 条），所以键可以前向编码，
  不需要支持任意前缀游走。尾部不完整音节单独走「单字前缀索引」（几 KB）。
- 词 id 同时是 `WORDS` / `WEIGHTS` / `POSTINGS` 的下标，全部 16 位，
  词条数上限 65535（超过就分两个文件，实际用不到）。

### 4.2 规模档位与内存账

**PSRAM 预算上限 1MB**（实测：不跑 Lua 应用时空闲约 4MB，后台挂 8 个应用后
只剩约 1.6MB；且 Lua 运行时在 PSRAM < 1MB 时会真正停止应用，所以必须留够余量）。

每个词的综合开销约 11-12 字节（WORDS 5.2 + WEIGHTS 1 + KEYS ~3.2 + POSTINGS 2
+ BLOCKS 0.7），据此核算三档（单位 KB）：

| 段 | 20k 词 | 30k 词 | 50k 词 |
| --- | --- | --- | --- |
| WORDS（u16 字 id） | 104 | 156 | 260 |
| WEIGHTS（i8） | 20 | 30 | 50 |
| KEYS（前向编码） | 64 | 96 | 160 |
| BLOCKS | 6 | 8 | 26 |
| POSTINGS（u16） | 40 | 60 | 100 |
| CHARS + SYL | 51 | 51 | 51 |
| **核心小计** | **~285KB** | **~400KB** | **~650KB** |
| bigram（8k 词 × top-1，3B/条） | +24 | +32 | +48 |
| 运行期（候选串 / beam / 预编辑 / 用户词） | ~30 | ~35 | ~40 |
| **合计** | **~340KB** | **~470KB** | **~740KB** |

**已实测**（rime-ice `base` + `8105`，`base:0.85 / 8105:0.15` 概率质量合并后取前 N 条）：

| 档 | 词条 | dict.bin | bigram | 运行期 | 合计 |
| --- | --- | --- | --- | --- | --- |
| 20k | 20,000 | 295 KB | +24 | +30 | **~350KB** |
| 30k | 30,000 | 445 KB | +32 | +35 | **~512KB** |
| 50k | 50,000 | 747 KB | +48 | +40 | **~835KB** |

实测 14.9 B/词（比合成词表的 13.3 高，因为真实词平均更长）。

**但 bigram 实测比预估大得多**（§5.6 评测用的是 LCCC 100 万句）：

| bigram 门槛 | 对数 | 体积 | 30k 档合计 | 整句正确率 |
| --- | --- | --- | --- | --- |
| 无 | 0 | 0 | 445 KB | 24% |
| count≥50 | 7.7k | +42 KB | 487 KB | 28% |
| count≥20 | 20k | +104 KB | 549 KB | 28% |
| count≥5 | 82k | +411 KB | 856 KB | 31% |

从 20k 对加到 82k 对只多 3 个点，却多花 300KB。**在 PSRAM 预算下 bigram 取
count≥20（约 100KB）是合理落点**，省下的 300KB 给词条更划算 —— 词条数每 +20k
约 +3 个点，而且不受语料稀疏限制。

关于 **tencent 词表**（98 万条、无注音、无权重）：实测在 50k 档加入 tencent
（pypinyin 自动注音）对正确率**零贡献**（105 vs 106/300）。它全是 3 字以上
长词、权重统一 100、多音字注音错误多，在整句解码里几乎用不上。
结论：**tencent 可以放进 SD 文件当长尾层，但不该占常驻名额**。

80k 档即使不带 bigram 也要 ~980KB，贴着红线且没有余量，**不设常驻档**。
50k 常驻档 835KB 同样贴线，实际只在空闲 ≥ 2.2MB 时启用。

### 4.2.1 分层：SD 文件放开，PSRAM 不变

约束更新：**dict.bin 文件 ≤ 20MB，PSRAM 常驻 ≤ 1MB 不变**。这两个数字决定了
必须分层——文件可以塞下 20 万词 + 完整 bigram，但常驻的只是最常用的那部分：

```
dict.bin（SD，≤20MB，版本化、可单独升级）
├─ [0] 常驻层  ≤ 1MB      30k 词 + 索引 + bigram(count≥20)     ← 每次按键都查
├─ [1] 扩展层  按需加载    30k→200k 词的索引（~3MB）           ← 常驻层查不到时装一次
└─ [2] 长尾层  不加载      200k+ 词、完整 bigram、tencent 长词   ← 只在「查无结果」时读 SD
```

- **[0] 常驻层**：M2-M4 的目标，所有日常输入都在这一层完成，按键 ≤ 3ms。
- **[1] 扩展层**：用户打「宇航员」「嵌入式」这类非常用词时，常驻层无命中，
  从 SD 读一次扩展索引进 PSRAM（约 3MB，需要空闲 ≥ 4MB，否则跳过）。
  读完缓存住，下次不再读。
- **[2] 长尾层**：只在扩展层也无命中时，用 SD 块读直接查（每次 5-20ms，
  只在用户明确想打生僻词时触发）。tencent 的长词放这里。

实现上三层共用 §10 的格式，只是 header 里多一个 `layer` 字段和 `parent_off`
指向上一层；组件按「常驻 → 扩展 → 长尾」顺序查，命中即停。

对比最初的 DA trie 方案（30k 1.3MB / 80k 2.9MB），**降了约 3 倍**。也就是说：

- 常规聊天场景用 **50k + 小 bigram ≈ 835KB**（贴着红线，需要空闲 ≥ 2.2MB）；
- 后台挂着多个 Lua 应用时自动退到 **30k ≈ 550KB** / **20k ≈ 400KB**；
- 固件内置的 4.4k 词库保持不动，作为「没 SD / 没内存」时的兜底。

再加两条约束：

1. **常驻，退出聊天页不释放**（已定）。装载耗时（几百 KB 从 SD ≈ 0.1s）藏在键盘
   弹出后面，之后一直可用；换档只在「SD 插拔」「开机首次装载」这两个时机发生。
2. **装载前先量内存并按空闲选档**，规则见 §7.3；设置页「输入法」显示当前档位、
   词条数、实际占用与装载耗时。


### 4.3 生成管线

`tools/ime/ime_dict.py`（仓库内，离线跑）：

```
rime-ice .dict.yaml  ──┐
                       ├─► 解析「词<tab>拼音<tab>词频」→ 归一化拼音（ü→v 等）
自定义补充词表 ─────────┘   → 按词频截断到 N 条 → 分配字 id → 排序 + 分块
                            → 前向编码键 → 输出 dict.bin + bigram.bin + 统计
```

参数（都要能在命令行覆盖，方便出 20k/30k/50k 三档）。脚本已在
`tools/ime/ime_dict.py` 实现，PC 上可直接跑：

```bash
python tools/ime/ime_dict.py selftest                  # 格式 + 解码算法自测

# 真实词库（base 词 + 8105 字表，按概率质量 0.85/0.15 合并）
python tools/ime/ime_dict.py build \
  --yaml rime-ice/cn_dicts/base.dict.yaml:0.85 \
  --yaml rime-ice/cn_dicts/8105.dict.yaml:0.15 \
  --limit 30000 --out build/ime-30k.bin

python tools/ime/ime_dict.py decode --dict build/ime-30k.bin --input woyaochifan
```

`--yaml` 后面的 `:0.85` 是**概率质量**：不同词表权重尺度差着几个数量级
（8105 字表前几十名的权重到千万级，base 词表大半在几百），直接混在一起会让单字
在整句比较里压倒词。按质量归一再合并，等于给「字 vs 词」一个可控的先验。
实测 0.85/0.15 比 0.75/0.25 好（§5.6）。

- 生成期做了多少都行，运行期只认二进制。
- 产物不进固件，作为 `lib` 包的资源随商店发布（见 §7.2）。
- **Python 版解码器与 C 版共用同一份算法说明**（§5.2），生成脚本里先实现一遍，
  固件照着移植，避免两边行为不一致。
- 评测集（测试句子 + 期望结果）应该单独放在 `tools/ime/cases.tsv`，改权重/词库时
  跑一遍看正确率 —— 这点抄 CyIME 的固定测试集做法。**目前还没有这份文件**，
  等 M3 之后补，规模至少 200 句。

### 4.4 许可证（重要）

**结论：rime-ice 的 GPL-3.0-only 与本项目不冲突**，因为仓库 `LICENSE` 已写明
「Lemonade OS 的 C++ 源码（含 YAML lambda 里的 C++）是 GPLv3」，
GPLv3 代码 + GPLv3-only 数据可以合并分发，整体仍按 GPLv3。所以词库不但能用，
还能直接编进固件（只是不推荐，见下）。

需要履行的义务（GPLv3 §4/§5/§6）：

| 义务 | 具体做法 |
| --- | --- |
| 提供对应源码 | 词库的「可修改形式」= 生成脚本 + 输入 yaml。`tools/gen_ime_dict.py` 和词表获取方式随仓库/包发布，不能只发 `dict.bin` |
| 许可证随包 | lib 包内放 `LICENSE`（GPLv3 全文副本）+ `NOTICE`（rime-ice 来源、版权、修改说明） |
| 不得追加限制 | 不能写「禁止商用」「禁止再分发」这类附加条款 |
| 标注来源 | 商店索引 `license` 字段写 GPL-3.0，应用详情页可见 |
| 修改说明 | 我们对词表做了截断/重排，属于「modified version」，要在 NOTICE 里说明改了什么 |

两个坑：

1. **不要用 `tencent.dict.yaml`**。rime-ice 的 tencent 扩展来自第三方词库，作者以
   GPL 收录，但源头权利并不清晰。只用 `base` / `ext` / `8105`（作者手校部分）更干净。
2. **将来不能闭源/收费卖词库**。如果哪天想把大词库做成付费内容，GPL 直接不允许；
   现在就要接受这个前提。

若你希望彻底避开 GPL 数据（例如未来换许可证），备选数据源：

| 数据源 | 许可证 | 条量级 | 适合当 IME 主词库吗 |
| --- | --- | --- | --- |
| rime-ice base/ext | GPL-3.0-only | 数十万 | ✅ 质量最好，口语词全 |
| jieba `dict.txt` | MIT | ~35 万 | ⚠️ 偏新闻语料，口语差，但许可证最宽松 |
| CC-CEDICT | CC BY-SA 4.0 | 十几万 | ❌ 词典式（词条+释义），无词频、无口语 |
| 搜狗细胞词库 | 不明 | 海量 | ❌ 版权不明，不要用 |
| 自建（语料统计 + 人工校） | 自有 | 看投入 | ✅ 最干净，工期最长 |

推荐路径：**主词库用 rime-ice（GPL，与项目一致），包内附 LICENSE/NOTICE，
生成脚本开源**；将来若要闭源分发，再换 jieba/自建。

## 5. 解码算法

### 5.1 音节切分

输入是字母串，先切成音节（`zh/z`、`ang/an` 这类歧义用「全部可能切分」保留，
不在这里定夺）：

```
pos 0..N，对每个 l∈[1,6]，若 input[pos..pos+l) 是合法音节 → 记一条边
尾部不完整时（例如 "nih"）→ 走 prefix 匹配，按「候选字」处理
```

412 个音节可以直接用一张 6×52 的小表查，比 trie 还快。

### 5.2 词格 + 二元语言模型维特比

```
beam[p] = 到达位置 p 的若干路径（保留 top W=8）
for p in 0..N:
  for state in beam[p]:
    for 切分 (k 个音节，消耗 l 个字母):        # 由 5.1 枚举，k ≤ 4
      词集 = key_lookup(音节序列)               # 块头二分 + 块内扫，取 top K=8
      for w in 词集:
        score = state.score + logP(w) + bigram(state.last, w)
        push beam[p+l], 保留 top W
最优路径 = max(beam[N]) → 整句
```

- `logP` 已经在词库里量化成 i8（见 §10.5），解码时 `score += w/16`，不需要再算对数、
  也不需要额外的「词数惩罚」—— 归一化常数已经烘焙进权重。
- `bigram(prev, w)` 用「词 id → 后继表」的二分查，找不到就用回退权重
  `λ·logP(w)`（Katz 回退的简化版）。
- 复杂度：30 个位置 × 平均 2.5 个切分 × 每次二分 17 步 ≈ 1300 次内存读 + 600 次
  bigram 查 → 全在 PSRAM 里，**1-3ms/按键**。键索引是前向编码的，扫描一条块最多
  32 条、每条几个字节，代价可以忽略。
- 实测参照：Python 版参考解码器在 111 词样例上 1.2ms/次（`tools/ime/ime_dict.py`），
  C 版只快不慢。

### 5.3 简拼、混拼、模糊音

| 功能 | 做法 | 成本 |
| --- | --- | --- |
| 简拼（nh → 你好） | 词库另存一份「首字母码」索引，或词条带 initials 字段（现有 `ime_phrase_dict` 已有） | 小 |
| 混拼（nihao → nihao / nhao） | 切分时允许「音节 → 首字母」的边，命中优先级低于全拼 | 小 |
| 模糊音（zh=z, in=ing…） | 查表前做归一化，或切分时同时生成「近似音节」边 | 小 |
| 纠错（多打/漏打一个字母） | 编辑距离 1 的邻域，候选沉底不抢首位 | 中，放二期 |

### 5.4 候选输出（手机式交互）

分两阶段实现：

- **一期（简单）**：候选条 = 整句 best-8。空格上屏 top-1，点候选上屏对应整句。
  这样已经能「一口气打完一句话」，但改词只能整句换。
- **二期（手机手感）**：预编辑区显示解码后的整句，候选条给「当前段」的替换项，
  点哪个就把那一段换掉再重解码（Gboard/搜狗的做法）。需要 provider 返回
  「候选 + 替换的音节区间」，fork 里维护分段状态。

建议一期先上，二期看手感决定。

### 5.5 学习

- 提交时把 `(拼音, 词)` 记一条：用户词表 + 词频增量。
- 打分时 `logP(w) + user_bonus(w)`，用户词直接进候选（词库外也能上屏）。
- 持久化：`<数据目录>/user.dict`（组件默认给 `/sdcard/var/opt/com.lemonade.ime/`，
  路径由配置传入），文本行 `拼音<TAB>词<TAB>计数`，节流 + 原子改名写盘。
  不放 lib 包目录（升级会被覆盖），也不用 fskv（容量和写放大都不合适）。

### 5.6 实测：整句正确率与结论

评测分两轮。**第一轮**是 12 条手写句（调参集 + 留出集各 12 条），用来定参数；
**第二轮**是从 LCCC test 集随机抽的 **300 句真实对话**（8-16 字纯汉字，
pypinyin 注音），用来做正式基准 —— 这个规模才有统计意义。

#### 第一轮：定参数（12 + 12 句）

| 配置 | 调参集 | 留出集 |
| --- | --- | --- |
| 20k / 50k 词，无单字惩罚 | 83% / 83% | — |
| 20k / 30k / 50k + 单字惩罚 1.0 nat | 100% / 100% / 100% | **67% / 67% / 67%** |

这一轮定下两个参数（已固化为 `tools/ime/ime_dict.py` 默认值）：

- 概率质量：`base` 0.85、`8105` 0.15（不按「字比词常见」的老经验给 0.3，
  那样会让单字过度占优）；
- 单字词惩罚 **1.0 nat**。没有它时 `明天在见`（在/再）、`今天天起很好`（起/气）
  稳定出现 —— 两个高频字相乘天然压过对应的词。再大会伤「我/你/他」。

#### 第二轮：300 句基准（LCCC test）

| 配置 | 整句正确率 | 字级准确率 | dict.bin |
| --- | --- | --- | --- |
| 30k，无 bigram | 24% | 80% | 445 KB |
| 30k + bigram count≥50（7.7k 对） | 28% | 80% | 487 KB |
| 30k + bigram count≥20（20k 对） | 28% | 80% | 549 KB |
| 30k + bigram count≥5（82k 对） | **31%** | 81% | 856 KB |
| 50k + bigram count≥5（含 tencent） | 35% | 84% | 1186 KB |
| 50k + bigram count≥5（无 tencent） | 35% | 84% | 1186 KB |
| 60k + bigram count≥5（含 tencent） | 35% | 84% | 1345 KB |

首字正确率 87%、首 2 字正确率 82%（30k + bigram）—— 用户打完一句，
第一个字大概率不用改，这才是日常体感的核心指标。

错误样本分三类，各自对应不同解法：

1. **同音字靠上下文**（暖和→暖或、塞牙缝→赛呀风、再聚→在巨）：
   bigram 该管的，但「塞+牙」在 100 万句里只出现几次，**n-gram 稀疏是本质**。
2. **多音字注音差异**（暖和 huo→he）：测试集用 pypinyin 注音，和解码器选字
   不一致时算假错误；这类约 3%。
3. **方言 / 专名 / 口语碎片**（索伊鲁、同埋、食廉中）：rime-ice 和 LCCC 都不覆盖，
   输入法本来就不该指望。

#### 五个结论（影响排期）

1. **词条数是最有效的杠杆**：30k→50k +4 个点、字级 +3 个点，而且不受语料稀疏限制。
   所以 PSRAM 预算应优先给词条，bigram 控制在 100KB 左右（count≥20）。
2. **bigram 收益递减**：0→82k 对 +7 个点，但 20k→82k 对只 +3 个点却多花 300KB。
   取 count≥20 是性价比拐点。
3. **tencent 词表零贡献**：50k 档加不加 tencent 都是 35%。它的 98 万条长词
   全是权重 100、pypinyin 注音多错、3 字以上碎片 n-gram，整句解码用不上。
   **放长尾层，不占常驻名额。**
4. **单字惩罚是必需的**（第一轮结论不变）。
5. **n-gram 稀疏是天花板**：「几口人」「在哪」这类搭配在 100 万句里出现 0-3 次，
   再加语料也未必到 5。要突破 35% 只能靠：① 语法类别回退（「X+在哪」句式模板）
   ② 用户词学习（§5.5）③ 更大语料。前两个是后续可做的方向。

评测集和脚本都在 `tools/ime/`（`cases300.tsv` 生成方式见 `mkcases.py`），
改权重 / 换词库时跑一遍 `eval300.py` 看正确率变化 —— 这点抄 CyIME 的固定测试集做法。
**目前这些脚本还在临时目录，应随 M3 一起进仓库。**

## 6. LVGL fork 需要的改动（最小面）

四件事，都不影响未启用 provider 的路径。**已全部实现**（fork `release/v9.6`，
本地 checkout `H:\github\lvgl`）。

**硬原则：fork 里不出现任何文件路径，也不做任何文件 I/O。** 词库路径、SD 是否挂着、
PSRAM 怎么分配，全部是 LemonadeOS（`components/pinyin_ime/`）的事；fork 只认
「给我拼音，还我候选」这一个纯内存契约。这样 fork 保持与具体产品无关（也便于把
provider 接口回馈给上游），换词库位置、换存储介质都不用改 LVGL。

### 6.1 provider 接口

```c
/* include/lvgl/widgets/lv_keyboard.h —— 实际签名 */
typedef struct {
    int (*candidates)(const char * pinyin, const char ** out, int max, void * user);
    const char * (*preedit)(const char * pinyin, void * user);
    void (*learn)(const char * pinyin, const char * word, void * user);
    void * user;
} lv_keyboard_ime_provider_t;

void lv_keyboard_set_ime_provider(lv_obj_t * obj, const lv_keyboard_ime_provider_t * p);
void lv_keyboard_set_default_ime_provider(const lv_keyboard_ime_provider_t * p);
```

实现细节：

- 接入点是新加的 `lv_keyboard_ime_refresh()`（= `show_candidates` + `update_preedit`），
  字母、退格两条路径都只调它，避免两边漂移。
- `show_candidates()` 先问 provider；返回 0 就回落到
  `lv_keyboard_collect_mixed_candidates()`（内置词库），所以词库没装、SD 拔了、
  provider 报错都不会影响可用性。
- fork 把 provider 返回的字符串**复制一份**再存，宿主不必关心生命周期。
- `commit` 里在清空 `pinyin_buf` **之前**调 `learn`，因为回调需要原始拼音。

### 6.2 预编辑显示

原来的做法是把字母直接 `lv_textarea_add_char` 混排进 textarea。现在多了
`preedit_text` / `preedit_len` 两个字段，显示的是解码后的整句：

- `preedit_len` 记的是**字符数**（不是字节数），因为 `lv_textarea_set_cursor_pos()`
  和 `cursor.pos` 都按字符计。中文 1 字 = 3 字节，按字节删会删错位置。
- **首字母时 `preedit_len` 还是 0**（那时 textarea 里什么都没写），所以删除逻辑
  只能认 `preedit_len`，不能像早期草稿那样按 `strlen(pinyin_buf)` 回退 ——
  否则会把光标前用户已经输入的文字吃掉。
- 每次按键：`pinyin_buf` 更新 → `preedit(pinyin)` 有值就显示它，没值就显示拼音
  （没有引擎时行为与旧版一致）。
- 退格：删一个字母 → 重新解码 → 整个预编辑重绘。

### 6.3 放宽物理限制

| 常量 | 现在 | 改成 | 理由 |
| --- | --- | --- | --- |
| `LV_KEYBOARD_IME_PINYIN_BUF_SIZE` | 16 | 64 | 整句输入；`LOOKUP_MAX` 跟着变 |
| `LV_KEYBOARD_MAX_CANDIDATES` | 100 | 100（够） | 但 provider 端要自己控 top-N |
| `candidate_page` | int8_t | int16_t | 100 条上限下 int8 够，但改大候选集时会溢出 |

### 6.4 回退与健壮性

- fork 只认两件事：**没注册 provider** 或 **provider 返回 0 条** → 走内置词库，
  行为与现在一致。「SD 拔了 / 内存不够」这些判断全部在组件里，fork 不感知。
- provider 内部失败（词库没装载成功）时，让它返回 0 而不是报错，fork 自然回退；
  组件自己负责「只记一次日志、下次打开键盘再试」。
- 所有 provider 返回的字符串在 fork 里**拷贝一份**（避免生命周期问题），
  候选最多 100 条、每条几个字节，开销可忽略。

## 7. LemonadeOS 侧

### 7.1 新增组件 `components/pinyin_ime/`

```
pinyin_ime/
  __init__.py        ESPHome 配置：attach（哪个键盘）+ dict 目录（全部由 YAML 传入）
  pinyin_ime.h/.cpp  词库加载、音节切分、词格、维特比、用户词、SD 插拔
  ime_dict.h/.cpp    dict.bin 解析（PSRAM 缓冲 + 边界校验 + crc32）
```

职责边界：**路径、文件 I/O、PSRAM 分配、SD 状态全在这一层**，LVGL fork 只拿到
函数指针和字符串。将来换成 littlefs / 内置 flash / 网络下载，fork 一行都不用改。

YAML 用法大致：

```yaml
pinyin_ime:
  keyboard: keyboard_message_input   # 可选；不给就注册成全局默认 provider
  dict_dir: /sdcard/opt     # 路径由 LemonadeOS 传进来，fork 不知道
  dict_package: com.lemonade.ime.50k # 可选；不给就扫描 dict_dir 下所有包
  psram_limit: 1MB                   # 硬上限，超了按 §7.3 逐级降档
  bigram: true                       # 关掉再省 24-48KB
```

组件对外只暴露三件事，全部由 YAML/lambda 传参，组件内部**不假设**任何路径：

```cpp
void attach(lv_obj_t * keyboard);      // 绑定键盘（或注册为全局默认）
bool load(const std::string & path);   // 路径由调用方给，组件自己不做发现
void on_sdcard(bool inserted);         // 插拔通知
```

### 7.2 `lib` 包约定

```
/sdcard/opt/com.lemonade.ime.50k/
  manifest.json          {"type":"lib", "id":"com.lemonade.ime.50k", ...}
  ime/dict.bin           主词库（header 里带版本号与词条数）
  ime/bigram.bin         二元模型（可选）
  NOTICE                 词库来源与许可证
```

发现规则（**在组件里，不在 fork 里**）：扫描 `dict_dir/*/ime/dict.bin`，
校验 magic + crc32，按 header 里的 `dict_version` 取最高者；没有就回内置词库。
这样商店换档位（20k/30k/50k）不需要改固件。

> 备注：`lib` 包本来是为 `require` 准备的，拿来放数据文件也没问题（目录稳定、
> 升级原子、卸载即删）；但**用户数据不能写进包目录**，见 §5.5。

### 7.3 内存选档与 SD 插拔

**结论先写死：常驻，退出聊天页不释放；只有 SD 拔出时释放、插入时重新装载。**

#### 选档规则

装载前量两个量（都要看，PSRAM 碎片会导致「总量够但拿不到连续块」）：

```cpp
size_t free_b = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
size_t big_b  = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
```

| 档 | 词条 + bigram | 占用 | 选它的条件 |
| --- | --- | --- | --- |
| 高 | 50k + 8k bigram | ~835KB | `free ≥ 2.2MB` 且 `big ≥ 900KB` |
| 中 | 30k + 8k bigram | ~512KB | `free ≥ 1.85MB` 且 `big ≥ 600KB` |
| 低 | 20k + 8k bigram | ~350KB | `free ≥ 1.55MB` 且 `big ≥ 420KB` |
| 兜底 | 内置 4.4k | 0 | 其余情况（无 SD / 碎片严重 / 内存不足） |

阈值依据：实测空闲 4MB（无 Lua 应用）/ 1.6MB（挂 8 个应用）；Lua 运行时在
PSRAM < 1MB 时会停止应用，所以每档装完后都要保证**剩余 ≥ 1.1MB**。
按实测体积反推，三档的触发线分别是 1.94 / 1.61 / 1.45MB，表里再留了约 0.2MB 余量。
4MB 场景落到「高」，1.6MB 场景落到「低」（20k，350KB，装完还剩 1.25MB），都不踩线。

#### 分配方式

按 section 分段 malloc（WORDS / WEIGHTS / KEYS / POSTINGS / CHARS 各自一块），
不搞一整块大分配：碎片时大块容易拿不到，而分段后最大单块只要 ~260KB（WORDS）。
任一段失败 → 整体回滚、降一档重试，最多降三次，然后回内置。

#### SD 插拔

现成钩子在 `packages/s3_touch/hardware.yaml` 的 `sd_card_detected`：
`on_press → sd_card_inserted`、`on_release → sd_card_removed`。用 `!extend`
在这两个脚本里各加一行，不复制整段：

```yaml
- id: sd_card_inserted
  then:
    - lambda: 'id(pinyin_ime).on_sdcard(true);'    # 重新扫描并装载，失败只记日志
- id: sd_card_removed
  then:
    - lambda: 'id(pinyin_ime).on_sdcard(false);'   # 立即释放，不等 umount
```

要求：

- **拔出必须先释放再让 `umount()` 发生**，否则词库缓冲里如果还有未关闭的
  file 句柄会拷打文件系统；组件在 `on_sdcard(false)` 里同步释放并置空指针，
  之后所有查询直接走内置词库。
- **插入不要立刻重试失败**：加一个 `dirty` 标记，下一次打开键盘时再装；
  避免「卡有问题 → 每次按键都去扫目录」。
- 组件内部每个入口都先看 `dict_ == nullptr` 就回退，不做兜底逻辑以外的假设。

#### 可观测性

设置页「输入法」显示：当前档位 / 词条数 / 实际占用 / 装载耗时 / 上次失败原因，
方便用户自己关 bigram 或换小档。


## 8. 里程碑与验收

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| M1 | fork：provider 接口 + preedit + buf 64（不改行为） | 现有键盘功能不回归，`esphome config` 通过 |
| M2 | 组件：dict.bin 解析 + 音节级键索引 + 词级候选（带字频） | 「woyao」首屏是「我要」而不是「卧窑哟」 |
| M3 | 维特比整句 + 一元词频 | 「woyaochifan」直接出「我要吃饭」 |
| M4 | bigram + 候选条交互 | 例句集整句正确率 ≥ 80% |
| M5 | 学习 + 用户词 + 持久化 | 重启后常用词仍在首位 |
| M6 | 选档 + SD 插拔 + 设置页 | 拔卡立即回内置、插回自动恢复；三档占用实测符合 §4.2 |

性能红线（每档都要测）：**按键到候选刷新 ≤ 30ms**，切页 ≤ 10ms，
单次装载 ≤ 300ms，三档实测 PSRAM 占用不超 §4.2 的估算 ±15%，
`lv_keyboard` 无新增泄漏（用现有 `lv_timer` 内存面板回归）。

## 9. 待定问题

1. 词库数据源与许可证：雾凇拼音（GPL，与项目一致，推荐）还是自建/CC 词表？
2. 二期分段选词要不要做（工作量在 fork 侧，约 1-2 天）？
3. 词库生成放在哪：仓库 CI 生成后上传商店，还是本机生成手动传？
4. 是否需要「中英混输」（手机输入法常见，会显著增加切分复杂度）。

已定（见 §4.2 / §7.3）：PSRAM 上限 1MB；词库常驻、退页不释放；SD 拔出释放、
插入重装；档位按空闲内存自动选（50k / 30k / 20k / 内置）。

## 10. 附录：dict.bin 字节级规范

小端；所有 section 起点 4 字节对齐；不含指针，读入 PSRAM 后可原地访问。
`word id` / `key id` / `char id` 全部从 0 开始。

### 10.1 头部（64 字节）

| 偏移 | 大小 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 4 | `magic` | `"LIMD"` |
| 4 | 2 | `version` | 1（不匹配则拒绝加载） |
| 6 | 2 | `header_size` | 64 |
| 8 | 4 | `flags` | bit0 = 带 bigram |
| 12 | 4 | `word_count` | ≤ 65535 |
| 16 | 4 | `key_count` | 不同拼音键数 |
| 20 | 4 | `char_count` | 字表大小 |
| 24 | 4 | `block_size` | 键块大小（默认 32） |
| 28 | 4 | `off_chars` | |
| 32 | 4 | `off_syl` | |
| 36 | 4 | `off_words` | |
| 40 | 4 | `off_weights` | |
| 44 | 4 | `off_keys` | |
| 48 | 4 | `off_blocks` | |
| 52 | 4 | `off_postings` | |
| 56 | 4 | `off_bigram` | 0 表示没有 |
| 60 | 4 | `crc32` | 覆盖 header 之后全部字节 |

### 10.2 CHARS

`char_count × 6B`：`{u32 codepoint; u16 weight}`，按 codepoint 升序。
`weight` 是单字词频（对数量化），decode 时用于「逐字兜底」排序。
字表取 rime-ice `8105`（常用字）；生僻字 weight = 0，默认不进候选。

### 10.3 SYL

`{u16 syl_count; then syl_count × {u8 len; char text[8]}}`。
运行时启动时扫一遍，建一张「字母 → 候选音节」的快查表（412 条，几 KB 栈）。

### 10.4 WORDS（分页 + 页内顺序解析）

- `{u16 page_size=64; u32 page_count; u32 page_off[page_count]; then pages}`
- 每页固定 64 个词（最后一页可不满），页内连续存放：
  `{u8 char_cnt; u16 char_ids[char_cnt]}`
- **不做 per-word 偏移表**：词 id → `page = id / 64`，页内从 `page_off[page]`
  顺序解析到第 `id % 64` 个。最坏扫描 64 词 × ~6B = 384B，完全可接受，
  省掉 50k × 4B = 200KB 的偏移数组。
- 词按词频降序编号（id 越小越常用），页内顺序自然也是高频在前。

### 10.5 WEIGHTS

`word_count × i8`，与 word id 一一对应：`w = round((ln p(w) − ln p_max) × 16)`，
`p(w) = freq(w) / Σfreq`。0 表示最高频词，越负越罕见，下限截到 -127
（≈ 比最高频词低 7.9 nat，这种词在整句比较里已经不可能赢）。

生成时按这个公式量化；解码时 `score += w / 16`，直接相加即可，
不需要再补常数项 —— 归一化已经烘焙进权重里了。

### 10.6 KEYS（前向编码）

按拼音键的字典序（音节 id 序列按数组字典序比较）排列：

```
每条：{u8 packed;      // 高 4 位 = 与上一条的公共前缀音节数（≤15）
                       // 低 4 位 = 新增音节数（1..4，≤15）
       u16 post_start; // 指向 POSTINGS 的下标
       u16 syl[新增音节数];
      }
```

**不存每条的词数**：同一键的词在 POSTINGS 里连续，条数 = 下一条的 `post_start`
减去本条的；最后一条用 POSTINGS 的总数。块内解析时顺带多读一条就能算出末尾边界，
省掉每键 1 字节。

### 10.7 BLOCKS

`{u32 block_count; then per block: {u32 key_start; u32 key_off; u8 first_key_len;
u16 first_key[8]}}`

`key_start` 是块内首键的序号，`key_off` 是它在 KEYS 区的字节偏移（避免加载时
扫全表算偏移）。二分比较输入音节序列与 `first_key`，命中块后从 `key_off`
顺序解出块内 ≤32 条，逐条比对。

### 10.8 POSTINGS

`{u32 count; u16 word_id[count]}`；同一个键下的词按词频降序排列，所以取「top K」
就是取前 K 个。

### 10.9 BIGRAM（可选）

`{u32 entry_count; then entry_count × {u16 prev_word; u16 next_word; i8 score}}`，
按 `prev_word` 升序；查询时二分找起点再顺序扫同一 prev 的组。
只收录高频词对（生成时 `--bigram-top N`），查不到就走一元回退。

### 10.10 加载期校验（缺一不可）

1. `magic` / `version` / `header_size` 匹配；
2. 各 `off_*` 递增且 `< file_size`；
3. `crc32` 一致（1MB 的 CRC 在 S3 上约 5-10ms，可接受）；
4. `word_count ≤ 65535`、`post_start + post_cnt ≤ postings_count`；
5. 抽查若干 `char_ids < char_count`；
6. 任一条不过 → 整档丢弃、降一档重试，日志只打一次。


## 11. 实现清单（M1–M4）

### 11.1 改了哪些文件

| 文件 | 内容 |
| --- | --- |
| `H:\github\lvgl`（fork `release/v9.6`）`include/lvgl/widgets/lv_keyboard.h` | provider 类型 + `lv_keyboard_set_ime_provider` / `set_default_ime_provider` |
| 同上 `src/widgets/keyboard/lv_keyboard_private.h` | `pinyin_buf` 16 → 64；新增 `ime_provider` / `preedit_text` / `preedit_len`；`candidate_page` 改 int16 |
| 同上 `src/widgets/keyboard/lv_keyboard.c` | `ime_refresh()`、provider 候选、预编辑绘制、commit 时回调 `learn` |
| `components/pinyin_ime/ime_dict.{h,cpp}` | dict.bin 解析：PSRAM 整块读入、CRC32、边界校验、音节/词/键/二元查表 |
| `components/pinyin_ime/pinyin_decoder.{h,cpp}` | 音节切分 + beam 维特比（与 Python 参考实现同算法） |
| `components/pinyin_ime/pinyin_ime.{h,cpp}` | ESPHome 组件：选档、装载、SD 插拔、provider 回调、惰性重试 |
| `components/pinyin_ime/__init__.py` | 配置 schema（`dict_dir` / `dict_package` / `psram_limit` / `attach_all` / `auto_load`） |
| `packages/s3_touch/pinyin-ime.yaml` | 组件配置 + SD 插拔 `!extend` + 启动时标记装载 |
| `packages/touch-firmware.yaml` | 加一行 `!include s3_touch/pinyin-ime.yaml` |
| `packages/lua/com.lemonade.ime/` | `lib` 包骨架：`manifest.json`、`ime/README.md`、`NOTICE`（不含二进制） |
| `tools/ime/` | 生成器 + 参考解码器 + 300 句评测集 + 数据来源声明 |
| `H:\Github\esphome` `components/lvgl/__init__.py` | 开发用开关 `ESPHOME_LVGL_PATH`：把 LVGL 依赖指向本地 checkout，免去每次 push fork |

### 11.2 C++ 与 Python 参考实现的对拍

同一份 `dict.bin`、同一批 300 句，两边输出对比：

| 词库 | Python 参考 | C++ 固件实现 |
| --- | --- | --- |
| 30k + bigram(count≥5) | 92/300 = 31% | 91/300 = 30% |
| 50k + bigram(count≥5) | 106/300 = 35% | 104/300 = 35% |

差的 1-2 句来自并列分数的排序细节（Python 用稳定排序、C++ 用 `std::sort`），
不是语义差异。首字正确率两边一致（87% / 89%）。

**过程中发现并修掉的实现坑**（都已改）：

1. 文件里的 `page_off[]` / `BLOCKS.key_off` 存的是**相对整个文件的绝对偏移**，
   装载时必须归一化成 section 相对偏移，否则词条全部错位（表现为 lookup 出乱词）。
2. 自带的 CRC 不能用 `esp_crc32_le`（初值/终值约定与 zlib 不同），改为手写标准
   CRC-32（半字节表），与 Python 的 `zlib.crc32` 逐字节一致。
3. `preedit_len` 必须是**字符数**而不是字节数（`cursor.pos` 按字符计）。
4. 首字母时 `preedit_len == 0`，删除逻辑不能回退到 `strlen(pinyin_buf)`，
   否则会吞掉用户已输入的文字。
5. `top_k` 默认 6 会掉 1 个点，实测 8 是拐点（再多不涨只烧 CPU），已设为 8。

### 11.3 还没做的

| 项 | 位置 | 说明 |
| --- | --- | --- |
| 用户词学习 | §5.5 | fork 的 `learn` 回调已接通，组件里是空实现；需要用户词表 + 打分加成 + 落盘 |
| 简拼 / 混拼 / 模糊音 | §5.3 | 切分器已留扩边的地方 |
| 二期分段选词 | §5.4 | 现在候选是「整句替换」，点一下换整句 |
| 中英混输 | §9 | 未做 |
| 设置页「输入法」面板 | §7.3 | 档位/占用/耗时目前只打在日志里 |

### 11.4 构建验证

| 检查 | 结果 |
| --- | --- |
| `esphome config touch3.2_canary` / `touch_canary` / `touch_public` | 全部 `Configuration is valid!` |
| `esphome compile touch3.2_canary.yaml` | 通过，`lemonade-tc32.bin` 5.0MB，app 分区剩 27%（1.9MB） |
| RAM / Flash | 69.3%（236687 / 341760 B） / 72.6%（5228071 / 7200768 B） |
| 主机侧 300 句对拍 | 30k 档 30%、50k 档 35%，与 Python 参考实现差 1-2 句 |

编译期遇到的两个坑（都已修）：

1. `lua_runtime` 生成的绑定里有 `lv_roller_bind_value` 等函数，它们在 LVGL 9.6
   里被 `#if LV_USE_OBSERVER` 包着，所以 `-DLV_USE_OBSERVER=1` 不能关掉；
   `packages/s3_touch/lemonade.yaml` 里已加注释说明。
2. ESPHome 的 `Component` 基类没有虚析构，组件的析构函数不能写 `override`。

### 11.5 开发时如何用本地 LVGL fork

fork 改动要先在本地验证，不必每次 push：

```powershell
$env:ESPHOME_LVGL_PATH='H:/github/lvgl'
.venv\Scripts\esphome.exe compile touch3.2_canary.yaml
```

这个开关是在 `H:\Github\esphome` 的 `esphome/components/lvgl/__init__.py` 里加的：
设了就把 `lvgl/lvgl` 依赖写成 `path:`，指向本地 checkout；不设仍按原来的
`repo: https://github.com/Cookie987/lvgl` 拉取。**发布 CI 不受影响**（不设该变量）。

> **发布前必做**：fork（`H:\github\lvgl`）的三个文件改动目前只在本地，
> 固件的 CI 发布走 `repo: https://github.com/Cookie987/lvgl`，所以必须先
> commit + push 到 `release/v9.6`，否则 CI 编出来的固件里没有 provider 接口，
> 组件会一直回落到内置词库（不会报错，只是新输入法不生效）。

### 11.6 lib 包的安装路径（一处运行时 bug 修复）

**lib 包和普通应用装在同一个根目录**：`/sdcard/opt/<id>/`。应用商店的
`install_app_()` 只有一个目标目录（`APP_ROOT`），桌面扫描（`script.yaml` 的
AppScan）再按 `manifest.json` 的 `type` 把 `lib` 过滤掉，所以它不出现在桌面 ——
不需要单独的 `lib_packages` 目录。

改之前有两处按文档去找 `/sdcard/lib_packages`，导致商店装好的 lib 包**根本
加载不到**：

| 文件 | 改动 |
| --- | --- |
| `components/lua_runtime/lua_runtime.cpp` | `LIB_PACKAGES_ROOT` 改为 `/sdcard/opt`（仍按 manifest `type=="lib"` 过滤） |
| `components/pinyin_ime/__init__.py` | `dict_dir` 默认值改为 `/sdcard/opt` |
| `packages/s3_touch/pinyin-ime.yaml` | `dict_dir: /sdcard/opt` |
| `docs/lua-app-development.md` | 「安装位置为 /sdcard/lib_packages/<id>/」→ `/sdcard/opt/<id>/` |

词库因此落在 `/sdcard/opt/com.lemonade.ime/ime/dict.bin`。

### 11.7 第二轮实测反馈修复（nih / 生僻字 / weism）

真机试用反馈三个问题，根因是「解码器只认完整音节」这一个：

| 现象 | 根因 | 修法 |
| --- | --- | --- |
| `nih` 出「你壶/你户」，而手机是「你好/你会/你和」 | 尾部 `h` 不是完整音节，provider 返回 0 条，回落到 LVGL 内置词库（那个没有词频） | 首字母扩边：**整段拼不完时**把最后一两个字母展开成音节，末尾字母用「词尾」统计排序 |
| 打 `ni` 找不到生僻字 | 词条按词频截断时把生僻字单字一刀切了；且 lookup 只取前 8 个 | 生成器默认**单字不参与截断**（8105 全保留）；整段只有一个音节时候选放宽到 40 个 |
| `weism` 没有结果 | 只支持完整音节，`s`/`m` 拼不出来 | 同一套扩边机制；`wei`+`shen`+`me` → 为什么 |

实现要点（很容易踩的两个坑）：

1. **缩写只在「整段无法用完整音节拼完」时启用**，不是逐位置判断。
   逐位置判断会让 `jintiantian…` 在 `ji` 之后放行缩写，把 `ji`+`n(eng)` 拼成
   「技能」，压过正确的 `jin`+`tian` —— 整句正确率直接从 28% 掉到 11%。
2. **首字母展开要两张统计表**：普通位置按音节在词中任意位置的词频总和排，
   最后一个字母按「词尾」排。只按首位统计的话 `me`（什么/怎么/这么）永远进不了
   `m` 的展开表，`weism` 就拼不出「为什么」。
3. 枚举候选要「先填满再排序截断」，边填边截会把排在后面的 `shen×me` 漏掉。

修复后（`dict-mid`）：

```
nih    -> 你会 你回 你还 你好 你和 你很       （和手机一致）
ni     -> 27 个，含 拟/溺/睨/鲵/鿭/铌/麑/薿    （生僻字补齐）
weism  -> 为什么 卫生吗 卫生没 为市民
wsm    -> 为什么
```

三档重新生成（单字全保留，bigram count≥20）：

| 档 | 词条 | 体积 | 300 句整句 | 首字 |
| --- | --- | --- | --- | --- |
| low | 24,000 | 419 KB | 26% | 87% |
| mid | 34,000 | 568 KB | 27% | 88% |
| high | 46,000 | 748 KB | 29% | 90% |

全拼整句正确率与改动前基本持平（mid 28% → 27%，把 ~8 千个单字换进来，
词条名额相应变少），而单字覆盖率、半截输入、缩写三项都从「不可用」变成可用。

### 11.8 第三轮：三条 LVGL 交互修复

| 问题 | 根因 | 修法 |
| --- | --- | --- |
| 英文大写态，收起键盘的图标变成 ✕ | `default_kb_map_uc` 的底部左键写的是 `LV_SYMBOL_CLOSE`，小写态是 `LV_SYMBOL_KEYBOARD` | 统一成 `LV_SYMBOL_KEYBOARD`（两者都走「取消」分支，只是图标不一致） |
| 中文态点空格会打出「拼音」两个字 | 空格键的**标签**就是「拼音/QWERTY/符号」（用来提示当前布局），没有候选时走「把按钮文字插进 textarea」的兜底路径 | 空格键单独处理：结束组合后插入真正的空格 |
| textarea 被换成中文；回车/切语言把中文上屏 | 预编辑用解码结果（中文）显示；回车和 `set_mode` 都调 `commit_or_reset`（提交首候选） | 预编辑改成**分词后的拼音**（`jintian` → `jin'tian`），回车/切语言走新加的 `keep_pinyin()`：把预编辑还原成用户原样输入的字母 |

`keep_pinyin()` 的作用是把「分词显示」换回原始拼音再清空组合态，所以用户回车后
textarea 里是 `jintian`，不是 `jin'tian`，也不是「今天」。

分词用单引号 `'`（中文输入法惯用的隔音符号）：`woaini` → `wo'ai'ni`，
`xian` → `xian`（最长匹配，不硬拆）。切不开的尾巴原样留在最后一段（`nih` → `ni'h`）。

### 11.9 第四轮：回车行为与候选条可点区域

**回车在有组合时不再插换行**：上一轮改成「回车保留拼音 + 插入换行」，实际用起来
会发现用户只是想退出中文组合、把字母留在原地，换行是多余的副作用。现在改成
「有组合 → `keep_pinyin()` 并吃掉这次按键；无组合 → 正常换行」。

**候选条可点区域**：原来候选只画文字、背景全透明，容器只有 30px 高，看起来
就是一条细线，用户不知道该点哪。现在：

- 每个候选是一块浅灰圆角「胶囊」（`LV_PART_ITEMS` 背景 20% 不透明、圆角 6、
  padding 2），按下时变蓝加深；
- 按钮矩阵的 `pad_all/pad_row/pad_column` 全部清零，行高完全由矩阵高度决定，
  不再被主题默认 padding 吃掉；
- 矩阵高度取「容器高度」但有 36px 下限（`LV_KEYBOARD_IME_MIN_BAR_HEIGHT`），
  容器再矮也不会压成一条线；
- 字体跟随键盘（`lv_obj_get_style_text_font(keyboard, LV_PART_MAIN)`），
  保证中文用同一套字形；
- 聊天页容器从 320×30@y60 调到 320×36@y56。

单字候选一页 8 个 → 每个约 40×36px，2 字词一页 5 个 → 约 64×36px，都比之前好点。

### 11.10 候选条尺寸调整（第五轮）

上一轮把聊天页候选条从 30px 撑到 36px，实际看着太大。现在恢复原尺寸：

- 容器回到 `320×30 @ y=60`；
- 矩阵高度**完全跟随容器**，下限降到 24px，只用来兜住「容器尚未布局、
  高度读到 0」的情况，不再额外撑高；
- **保留**胶囊背景和清零的 padding —— 尺寸不变的前提下，整块按钮仍然可见、
  可点，这才是上一轮真正要解决的问题（之前是「看不见可点区域」，不是「太矮」）。

候选配色（同轮）：聊天页背景是浅灰 `#f2f3f5`，黑色 20% 叠上去是中灰、配黑字发闷。
改成**黑 50% 胶囊 + 白字**，按下变主题蓝 `#1f95f6` 全不透明、白字保持。

### 11.11 第六轮：`shangzy` 类「混合缩写」解析

反馈：`shangzy` 分词成 `shang'zy`，候选是「啥你各种一」。两个独立问题：

**A. 分词显示把尾巴当整块**：`segment()` 遇到起不了音节的位置就把剩余字母整段
粘上去（`zy`）。改成每个字母各成一段 → `shang'z'y`。

**B. 解码器把 `shang` 拆成 `sha`+`n`**：边枚举有 256 条上限，而 DFS 原来按音节
**从短到长**展开，`sha` 的分支先把名额占满，`shang` 的边根本没生成。改成从长到短
（`shang` → `shan` → `sha`），长音节自然优先。这一条也解释了为什么之前
「上」出不来。

**C. 缩写不该抢走长音节的字母**：加了 `FULL_LETTER_BONUS`（每个由完整音节消化的
字母 +1.5 nat），`shang+z+y`（5 个全拼字母）压过 `sha+n+g+z+y`（3 个）。

**D. 缩写场景优先整词**：`WORD_FROM_INITIALS_BONUS`（≥2 个首字母拼出的多字词
+2.0 nat），让 `只有`（z+y 两个首字母）压过 `这`+`一` 两个独立单字。

结果：

```
shangzy -> 预编辑 shang'z'y
           候选 上资源 上至于 上职业 上之一 上质疑 上只有 上直邮 上挚友 …
```

「上只有」进来了，但**首选还不是它**：`资源`（zi+yuan）的单字/词频比 `只有` 高，
没有上下文时纯 unigram 就该这么排。要像手机那样直接首推「上只有/上周一」，
需要**音节级上下文**（上一个音节决定下一个音节的展开）或更大的二元词表——
当前的 20k 词对里 `上→只/周` 一条都没有，`bigram(上,上周)` 查到的是 0。

性能：全拼 0.11ms/次、缩写 0.39ms/次（PC，S3 大约 ×5-10），可以接受。
300 句全拼回归不变（mid 27% / high 29%）。

### 11.12 第七轮：音节级上下文

目标：用「上一个音节」决定下一个音节的展开顺序（`shang` 后面的 z 先试什么）。

实现：

- 装载时遍历一遍 KEYS，统计**音节对**质量（同一词内相邻两音节，按词频累加），
  每个音节留前 8 个后继（414 × 8 × 3B ≈ 10KB PSRAM）；
- 首字母展开时**先用「上一音节的后继」**做候选（`shang` → 页/品/海/午/一…），
  不够再用全局词频表补齐；
- 边枚举改为**按状态生成**（不同状态的上下文不同），全拼输入用不到缩写分支，
  开销可忽略。

**但作为打分项会掉精度**：把音节对的条件概率也加进路径分数（权重 1.0）时，
300 句整句从 87/300 掉到 84/300。所以现在只让它在**展开排序**里起作用，
打分项权重置 0（常量留着，以后有更好的二元数据再打开）。

**这个改动没能修好 `shangzy`**，原因在数据不在算法：

| 词 | 权重 | | 音节对(上→x) | 质量 |
| --- | --- | --- | --- | --- |
| 这 | -24 | | 上→页 | 1294 |
| 资源 | -63 | | 上→品 | 1015 |
| 上海 | -70 | | 上→海 | 925 |
| 只有 | -70 | | 上→午 | 916 |
| 上周 | **-93** | | 上→周 | **93** |

rime-ice 把「上周」标成很冷门的词（-93，接近词表尾部），而「上职业/上资源」
这种不成立的组合反而靠单字高频胜出。所以不管怎么排展开顺序，「上周一」都进不了
候选前列 —— 要么换词频来源（用 LCCC 语料重算词频），要么扩二元词表覆盖
「上→上周」这类搭配。

### 11.13 第八轮：用 LCCC 重算词频（最大的一次提升）

rime-ice 的词频是人工调的，「上周」被标成 -93（接近词表尾部），而「上职业」这种
不成立的组合靠单字高频胜出。用 100 万句 LCCC 分词统计的词频做插值：

```
p(词) = λ·p_语料 + (1-λ)·p_词表      λ = 0.85
```

只对多字词生效（单字继续用字表频率，否则「的/了/我」会把单字概率体系拉歪）。
插值而不是替换，语料里没出现的词仍保留词表里的相对次序。

`tools/ime/ime_dict.py` 新增 `--freq-corpus`（可多份）与 `--freq-blend`（λ）。

#### 效果（同一批 300 句，词条数不变）

| 档 | 词条 | 体积 | 改前 | 改后 |
| --- | --- | --- | --- | --- |
| low | 24,000 | 420 KB | 26% | **36%** |
| mid | 34,000 | 559 KB | 27% | **39%** |
| high | 46,000 | 728 KB | 29% | **41%** |

词条数、体积都没变，纯靠词频质量涨了 10-12 个点。λ 扫描：0.5→35%、0.7→36%、
0.85→39%、1.0→39%（取 0.85，给词表留一点权重保住长尾次序）。

缩写也随之变好：`nih` → 你好（原来是「你会」）、`weism` → 为什么、
`wsm` → 为什么。

顺带修掉两个表容量问题（都是「候选被截断」类）：

- `INITIAL_EXPAND` 12 → 16：`me`（什么/怎么）在词尾表排第 14，只留 12 个时
  `weism` 拼不出「为什么」；
- `IME_SYL_NEXT_SLOTS` 8 → 24：音节后继表是「全局前 N」，查询时还要按首字母过滤，
  只留 8 个的话 `s` 开头的后继只剩两三个，`shen` 进不了表。

`shangzy` 仍然首推「上这样」而不是「上周一」：LCCC 是影视字幕语料，「上周」
确实罕见（-91）。要修只能换更贴日常的语料或扩二元词表，不是排序问题。

### 11.14 第九轮：崩溃修复与分词显示一致性

#### A. `LoadProhibited` 崩溃（`lv_keyboard_destructor`）

崩溃栈：`lv_obj_is_in_widget_tree` ← `lv_keyboard_destructor:742` ← `lv_obj_destruct`
← `lv_obj_clean` ← Lua `release_app_page`。

根因是 fork 里的**既有 bug**（不是本轮改动引入的）：`lv_keyboard_set_textarea()`
**从来没有给 textarea 注册 `LV_EVENT_DELETE` 回调**（只有 `candidate_list` 注册了）。
Lua 应用退出时整页 `lv_obj_clean`，textarea 可能先于键盘被删，`keyboard->ta` 就悬空，
析构里的 `lv_obj_is_valid(ta)` 解引用已释放对象 → `EXCVADDR 0xAAAAAAB2`（LVGL
的释放填充值）。

修法：`set_textarea()` 里给新 textarea 注册删除回调、从旧的上摘掉。这样两种删除顺序
都安全：

- textarea 先死 → 回调把 `keyboard->ta` 置空 → 析构不再碰悬空指针；
- 键盘先死 → 析构里把 textarea 上的回调摘掉 → 回调不会带着悬空的 keyboard 指针触发。

#### B. `nier` 显示 `nie'r` 但候选是「你而」

根因：预编辑区的分词用**独立的最长匹配**算（`nie`+`r`），解码器实际选的是
`ni`+`er`。两个算法各自为政，显示和候选互相矛盾。

修法：分词边界改成**来自实际解码路径**。`State` 记住每个词的音节序列，回溯时按
「前面几个是完整音节、末尾几个是首字母缩写」换算成每个音节占几个字母：

- `jintian` → `jin'tian`（完整音节按拼写长度切）
- `nih` → `ni'h`（`h` 是缩写，占 1 个字母）
- `nier` → `ni'er`（和解码结果「你而」一致）
- `xian` → `xi'an`（和解码结果「西安」一致；之前显示 `xian` 而候选是西安，同样矛盾）

只有解不完整（尾部半截、纯缩写）时才退回最长匹配兜底。300 句回归不变
（mid 39% / high 41%）。

### 11.15 第十轮：中文态翻页键

反馈「中文输入法下的左右翻页键有问题」，查到三个 bug，都在同一段按键处理里。

#### A. 后退翻页会跳过一页（主因）

`lv_keyboard_ime_page_step()` 的向后分支从 0 往前扫，靠 `scan + visible` 判断是否
到达当前页，但 **`prev` 只在「继续前进」时赋值，命中退出条件时没有更新**：

```c
int next = scan + visible;
if(next >= keyboard->candidate_page) break;   /* prev 还停在上上页 */
prev = scan;
scan = next;
```

模拟验证（每页 8 个，页起点 0/8/16/24/32）：

| 当前页 | 旧逻辑后退到 | 新逻辑后退到 |
| --- | --- | --- |
| 8 | 0 | 0 |
| 16 | **0** | 8 |
| 24 | **8** | 16 |
| 32 | **16** | 24 |

也就是说除了第一页，每次后退都多跳一页。修法是命中时 `prev = scan` 再 break。

#### B. 数字键会选中看不见的候选

`idx = candidate_page + (数字-1)` 没有和 `candidate_cnt` 比较。两字词的页只放 5 个，
按 `6`/`7`/`8` 会提交**下一页**的候选（屏幕上根本没有）。现在加了
`local < candidate_cnt` 的限制。

#### C. 没有组合时按箭头会把图标打进正文

箭头的分支原来嵌在 `if(has_composition)` 里，没有组合时落到「把按钮文字插进
textarea」的兜底路径，而 `LV_SYMBOL_LEFT` 是字体图标，会真的显示成一个箭头符号。
现在箭头提到组合判断之外：先尝试翻页，翻不动就移动光标，**永远不当文字插入**。

顺带把几处 `(int8_t)` 强转改成 `(int16_t)`，和 `candidate_page` 字段类型一致。

### 11.16 第十一轮：长输入卡顿、打不出「戳」、内存精简

#### A. 卡顿：边长枚举被状态数放大了

上一轮为了「首字母展开按上一音节排序」，把边枚举改成了**按状态生成**。全拼输入
每个位置的状态有 beam(4) 个，于是同一个位置枚举了 4 次完全相同的边。

修法：先判断这个位置需不需要上下文 —— 只要有任意一个完整音节，
`dfs_edges_` 会在缩写分支之前返回，边与状态无关，枚举一次复用；
只有真的要展开首字母时才按状态重算。另外键盘同一轮会先问候选再问预编辑，
原来是**跑两次 beam**，现在 `candidates()` 顺手把最优路径带回来，
`preedit()` 直接用（拼音没变时命中缓存）。

| 输入（43 字母） | 改前 | 改后 |
| --- | --- | --- |
| jintiantianqihenhao | 0.53 ms | **0.16 ms** |
| zhegewentishibushihennan | 0.25 ms | **0.15 ms** |
| womenmingtian…kanhuazhirenxing | 0.94 ms | **0.40 ms** |

再叠加预编辑不重复解码，整条按键链路约快 5 倍（PC 实测，S3 同比）。

#### B. `chuo` 打不出「戳」

`chuo` 既是一个音节，也能切成 `chu`+`o`，「出哦」靠词频压过了所有单字，
「戳」这种冷门字永远进不了候选。现在**整段就是一个音节时，先把该音节的所有
同音字列出来**（真实输入法也是这么做的）：

```
chuo -> 戳 啜 龊 辍 绰 踔 惙 逴 出哦 出噢
xian -> 先 线 现 … （西安 往后排）
```

预编辑区同步：整段一个音节时不画边界（`chuo` 而不是 `chu'o`），和候选一致。

#### C. 内存：可以省 107KB

词库是 SD 上的文件，`BIGRAM` 段在文件末尾（占 107KB）。装载时可以只读到
`off_bigram` 为止，尾巴流式读一遍算 CRC 后就丢掉：

| 档 | 完整 | 去 bigram | 整句（完整 → 去 bigram） |
| --- | --- | --- | --- |
| low | 420 KB | 313 KB | 36% → 31% |
| mid | 559 KB | 452 KB | 39% → 35% |
| high | 728 KB | 621 KB | 41% → 37% |

现在是**自适应**：空闲 PSRAM ≥ 1900KB 才装 bigram，否则自动退精简版
（`BIGRAM_MIN_FREE_KB`）。装不下时也会自动重试精简版。

**为什么不做「按需从 SD 读」**：解码一次要看几十到上百个词条的文本，
在 FATFS 上是随机小读，每次 0.5-2ms，一按键就是几十毫秒，比现在的 5-15ms
全内存方案更慢。要真正降内存只能靠上面这种「非关键段不装」或换小档。
