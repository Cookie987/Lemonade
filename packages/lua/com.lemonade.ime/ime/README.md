# 拼音词库包（`type: lib`）

安装位置：`/sdcard/opt/com.lemonade.ime/`。

```
com.lemonade.ime/
  manifest.json      本文件所在（type=lib，不出现在桌面）
  ime/dict.bin       主词库（必需，格式 "LIMD"，见 docs/ime-pinyin-improvement.md §10）
  ime/dict-mid.bin   可选：中档词库（按档位自动选，见 §7.3）
  ime/dict-high.bin  可选：高档词库
  NOTICE             数据来源与许可证
```

固件侧由 `components/pinyin_ime/` 在启动后扫描 `/sdcard/opt`
下所有 `ime/dict*.bin`，按空闲 PSRAM 选一档装载；装载失败或没有 SD 卡时
自动回落 LVGL 内置的 4432 条小词库，不报错。

## dict.bin 怎么来

仓库**不提交**词库二进制（几 MB，且要跟随上游更新）。用 `tools/ime/` 生成：

```bash
# 一次性准备：rime-ice 的 base / 8105 词表 + LCCC 语料（见 tools/ime/README.md）
BASE="--yaml rime-ice/cn_dicts/base.dict.yaml:0.85 --yaml rime-ice/cn_dicts/8105.dict.yaml:0.15"
# 语料同时用于「词频插值」和「bigram 训练」
FREQ="--freq-corpus lccc_seg.txt --freq-blend 0.85"

# 低档（约 419KB）：PSRAM 紧张时用；注意 --limit 是「词条总数」，
# 单字表（约 8 千条）默认全保留，不参与截断，所以实际词条 = limit。
python tools/ime/ime_dict.py build $BASE --limit 24000 \
  --corpus lccc_seg.txt $FREQ --bigram-top 0 --bigram-min-count 20 \
  --out packages/lua/com.lemonade.ime/ime/dict-low.bin

# 中档（约 568KB，推荐默认）
python tools/ime/ime_dict.py build $BASE --limit 34000 \
  --corpus lccc_seg.txt $FREQ --bigram-top 0 --bigram-min-count 20 \
  --out packages/lua/com.lemonade.ime/ime/dict-mid.bin

# 高档（约 748KB，需要空闲 PSRAM ≥ 2.0MB）
python tools/ime/ime_dict.py build $BASE --limit 46000 \
  --corpus lccc_seg.txt $FREQ --bigram-top 0 --bigram-min-count 20 \
  --out packages/lua/com.lemonade.ime/ime/dict-high.bin
```

只放一个 `dict.bin` 也可以（所有档位共用它）。生成后整个目录打成 ZIP 上传
应用商店即可（ZIP 里保持 `manifest.json` 在根、`ime/*.bin` 在子目录）。

> bigram 用 `count≥20` 而不是 `count≥5`：后者多 300KB 只多 3 个点，不值
> （见 docs/ime-pinyin-improvement.md §4.2 的曲线）。

## 许可证

词库数据来自雾凇拼音（GPL-3.0-only）与 LCCC 语料（MIT），详见 `NOTICE`。
分发这个包时必须同时提供生成脚本与上游词表来源，不能只发 `dict.bin`。
