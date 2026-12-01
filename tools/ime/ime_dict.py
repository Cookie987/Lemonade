#!/usr/bin/env python3
"""LemonadeOS 拼音词库工具（PC 原型）：dict.bin 生成器 + 参考解码器。

格式规范见 docs/ime-pinyin-improvement.md §10。这个脚本存在的意义有两个：

1. 在动固件之前，把「词库体积」「解码算法是否真的能整句出词」验证掉；
2. 作为 C++ 实现的参照物 —— 同一份算法先在这里跑通，固件照着移植，
   两边结果可以对拍。

用法：
    python tools/ime/ime_dict.py selftest
    python tools/ime/ime_dict.py build --yaml a.dict.yaml --limit 50000 --out dict.bin
    python tools/ime/ime_dict.py decode --dict dict.bin --input woyaochifan
"""

from __future__ import annotations

import argparse
import math
import random
import struct
import sys
import zlib
from pathlib import Path

from pypinyin import lazy_pinyin, Style

MAGIC = b"LIMD"
VERSION = 1
HEADER_SIZE = 64
PAGE_SIZE = 64      # WORDS 分页：每页 64 个词
BLOCK_SIZE = 32     # KEYS 分块：每块 32 个键
MAX_KEY_SYL = 8     # 块头里首键最多存 8 个音节
LOG_SCALE = 16      # 权重 Q4.4：1 nat = 16 个单位


# --------------------------------------------------------------------------
# 生成
# --------------------------------------------------------------------------

def build(entries: list[tuple[str, list[str], int]],
          bigram: dict[tuple[int, int], int] | None = None) -> bytes:
    """entries: [(词, [音节...], 词频)]，返回 dict.bin 内容。

    bigram: {(prev_word_id, next_word_id): bonus}，bonus 是 Q4.4 的 nats，
    由 train_bigram() 算出。词 id 由词频排序决定，所以同一个 entries 生成的
    id 是稳定的，可以先建库→训练→再建库。
    """
    if not entries:
        raise ValueError("词表为空")

    # ---- 字表 ----
    chars = sorted({ch for text, _, _ in entries for ch in text})
    char_id = {ch: i for i, ch in enumerate(chars)}

    # ---- 音节表 ----
    syls = sorted({s for _, syl_list, _ in entries for s in syl_list})
    if len(syls) > 4096:
        raise ValueError("音节数超过 4096")
    for s in syls:
        if not s.isascii() or not s.isalpha() or len(s) > 8:
            raise ValueError(f"非法音节: {s!r}")
    syl_id = {s: i for i, s in enumerate(syls)}

    # ---- 词条：按词频降序编号 ----
    ordered = sorted(entries, key=lambda e: -e[2])
    total_freq = sum(e[2] for e in ordered)
    log_total = math.log(total_freq)
    logp_max = math.log(ordered[0][2]) - log_total

    words: list[list[int]] = []
    weights: list[int] = []
    keys_of_word: list[tuple[int, ...]] = []
    for text, syl_list, freq in ordered:
        ids = [char_id[ch] for ch in text]
        if not ids or len(ids) > 255:
            raise ValueError(f"词长非法: {text}")
        seq = tuple(syl_id[s] for s in syl_list)
        if not seq or len(seq) > MAX_KEY_SYL:
            continue
        words.append(ids)
        keys_of_word.append(seq)
        logp = math.log(freq) - log_total
        weights.append(max(-127, min(0, int(round((logp - logp_max) * LOG_SCALE)))))

    word_count = len(words)
    if word_count > 65535:
        raise ValueError("词条数超过 65535，需要拆档")

    # ---- 键：同拼音键归并，键内按词频降序（词 id 已是词频序）----
    posting_map: dict[tuple[int, ...], list[int]] = {}
    for wid, key in enumerate(keys_of_word):
        posting_map.setdefault(key, []).append(wid)

    keys = sorted(posting_map)
    postings: list[int] = []
    key_post: list[tuple[int, int]] = []
    for key in keys:
        lst = posting_map[key]
        key_post.append((len(postings), len(lst)))
        postings.extend(lst)
    if len(postings) > 65535:
        raise ValueError("postings 超过 65535")

    out = bytearray(HEADER_SIZE)

    # CHARS: u32 codepoint + u16 weight
    off_chars = len(out)
    for ch in chars:
        out += struct.pack("<IH", ord(ch), 100)

    # SYL: u16 count + {u8 len, char[8]}
    off_syl = len(out)
    out += struct.pack("<H", len(syls))
    for s in syls:
        raw = s.encode("ascii")
        out += struct.pack("<B", len(raw)) + raw.ljust(8, b"\0")

    # WORDS: 分页（页偏移表 + 页内顺序解析）
    off_words = len(out)
    pages = [words[i:i + PAGE_SIZE] for i in range(0, word_count, PAGE_SIZE)]
    out += struct.pack("<HI", PAGE_SIZE, len(pages))
    out += b"\0\0\0\0" * len(pages)
    page_off_pos = off_words + 6
    for i, page in enumerate(pages):
        struct.pack_into("<I", out, page_off_pos + i * 4, len(out))
        for ids in page:
            out += struct.pack("<B", len(ids)) + struct.pack(f"<{len(ids)}H", *ids)

    # WEIGHTS: i8（相对最高频词的 log 概率，Q4.4）
    off_weights = len(out)
    out += struct.pack(f"<{word_count}b", *weights)

    # KEYS: 前向编码（shared/new 打包成一个字节；词的个数由下一条的 start 推出）
    off_keys = len(out)
    block_meta: list[tuple[int, int, tuple[int, ...]]] = []
    prev: tuple[int, ...] = ()
    for i, (key, (pstart, _pcnt)) in enumerate(zip(keys, key_post)):
        if i % BLOCK_SIZE == 0:
            block_meta.append((i, len(out), key))
        shared = 0
        while shared < len(prev) and shared < len(key) and prev[shared] == key[shared]:
            shared += 1
        new = len(key) - shared
        if shared > 15 or new > 15:
            raise ValueError("shared/new 超过 4 位")
        out += struct.pack("<BH", (shared << 4) | new, pstart)
        if new:
            out += struct.pack(f"<{new}H", *key[shared:])
        prev = key

    # BLOCKS: {u32 count; per block {u32 key_start; u32 key_off; u8 len; u16 key[8]}}
    off_blocks = len(out)
    out += struct.pack("<I", len(block_meta))
    for start, byte_off, first in block_meta:
        out += struct.pack("<IIB", start, byte_off, len(first))
        out += struct.pack(f"<{len(first)}H", *first).ljust(MAX_KEY_SYL * 2, b"\0")

    # POSTINGS: {u32 count; u16 ids[]}
    off_postings = len(out)
    out += struct.pack("<I", len(postings))
    out += struct.pack(f"<{len(postings)}H", *postings)

    # BIGRAM（可选）：{u32 count; {u16 prev; u16 next; i8 bonus}[]}，按 (prev,next) 升序
    off_bigram = 0
    flags = 0
    if bigram:
        off_bigram = len(out)
        flags |= 1
        items = sorted(bigram.items())
        out += struct.pack("<I", len(items))
        for (a, b), sc in items:
            out += struct.pack("<HHb", a, b, max(-127, min(127, sc)))

    # 头部
    struct.pack_into("<4sHHIIIIIIIIIIII", out, 0,
                     MAGIC, VERSION, HEADER_SIZE, flags,
                     word_count, len(keys), len(chars), BLOCK_SIZE,
                     off_chars, off_syl, off_words, off_weights,
                     off_keys, off_blocks, off_postings)
    struct.pack_into("<I", out, 56, off_bigram)
    struct.pack_into("<I", out, 60, zlib.crc32(bytes(out[HEADER_SIZE:])))
    return bytes(out)


# --------------------------------------------------------------------------
# 读取 + 查询（镜像 C 实现的访问路径）
# --------------------------------------------------------------------------

class Dict:
    BLOCK_HDR = 4 + 4 + 1 + MAX_KEY_SYL * 2   # key_start, key_off, first_len, first_key[]

    def __init__(self, blob: bytes):
        if len(blob) < HEADER_SIZE:
            raise ValueError("文件太小")
        (magic, ver, hsize, flags, wcount, kcount, ccount, bsize,
         off_chars, off_syl, off_words, off_weights,
         off_keys, off_blocks, off_postings) = struct.unpack_from("<4sHHIIIIIIIIIIII", blob, 0)
        off_bigram, crc = struct.unpack_from("<II", blob, 56)

        if magic != MAGIC or ver != VERSION or hsize != HEADER_SIZE:
            raise ValueError("magic/version/header_size 不匹配")
        if zlib.crc32(blob[HEADER_SIZE:]) != crc:
            raise ValueError("crc32 不匹配")
        if wcount > 65535:
            raise ValueError("word_count 越界")

        self.blob = blob
        self.word_count = wcount
        self.key_count = kcount
        self.char_count = ccount

        self.page_size, self.page_count = struct.unpack_from("<HI", blob, off_words)
        self.page_off = struct.unpack_from(f"<{self.page_count}I", blob, off_words + 6)
        self.off_weights = off_weights
        self.off_keys = off_keys
        self.off_postings = off_postings

        self.chars = [chr(cp) for cp, _w in
                      struct.iter_unpack("<IH", blob[off_chars:off_chars + ccount * 6])]

        syl_count, = struct.unpack_from("<H", blob, off_syl)
        self.syls = []
        p = off_syl + 2
        for _ in range(syl_count):
            ln = blob[p]
            self.syls.append(blob[p + 1:p + 1 + ln].decode("ascii"))
            p += 9
        self.syl_id = {s: i for i, s in enumerate(self.syls)}
        self.max_syl_len = max((len(s) for s in self.syls), default=0)

        block_count, = struct.unpack_from("<I", blob, off_blocks)
        self.blocks = []
        p = off_blocks + 4
        for _ in range(block_count):
            start, byte_off, ln = struct.unpack_from("<IIB", blob, p)
            first = struct.unpack_from(f"<{ln}H", blob, p + 9)
            self.blocks.append((start, byte_off, tuple(first)))
            p += self.BLOCK_HDR

        self.postings_count, = struct.unpack_from("<I", blob, off_postings)

        self.bigram: dict[tuple[int, int], int] = {}
        if flags & 1 and off_bigram:
            n, = struct.unpack_from("<I", blob, off_bigram)
            p = off_bigram + 4
            for _ in range(n):
                a, b, sc = struct.unpack_from("<HHb", blob, p)
                self.bigram[(a, b)] = sc
                p += 5

    # ---- 词 ----
    def word_chars(self, wid: int) -> list[int]:
        page, slot = divmod(wid, self.page_size)
        p = self.page_off[page]
        for _ in range(slot):
            p += 1 + self.blob[p] * 2
        return list(struct.unpack_from(f"<{self.blob[p]}H", self.blob, p + 1))

    def word_text(self, wid: int) -> str:
        return "".join(self.chars[c] for c in self.word_chars(wid))

    def word_weight(self, wid: int) -> int:
        return struct.unpack_from("<b", self.blob, self.off_weights + wid)[0]

    # ---- 键 ----
    def _read_entry(self, p: int, prev: tuple[int, ...]):
        packed, pstart = struct.unpack_from("<BH", self.blob, p)
        shared, new = packed >> 4, packed & 0xF
        q = p + 3
        syl = struct.unpack_from(f"<{new}H", self.blob, q) if new else ()
        return prev[:shared] + tuple(syl), pstart, q + new * 2

    def _block_entries(self, block_idx: int):
        """解出该块（外带下一条，用来确定最后一个 key 的 postings 结束位置）。"""
        start, byte_off, first = self.blocks[block_idx]
        entries = []
        prev = first
        p = byte_off + 3 + (self.blob[byte_off] & 0xF) * 2
        pstart = struct.unpack_from("<H", self.blob, byte_off + 1)[0]
        entries.append([prev, pstart, None])
        i = start + 1
        while i < self.key_count and i < start + BLOCK_SIZE + 1:
            cur, ps, p = self._read_entry(p, prev)
            entries.append([cur, ps, None])
            prev = cur
            i += 1
        for k in range(len(entries) - 1):
            entries[k][2] = entries[k + 1][1]
        entries[-1][2] = self.postings_count
        return entries[:BLOCK_SIZE]

    def iter_keys(self):
        """顺序遍历所有键：(音节序列, [(word_id, weight), ...])。

        用来在装载时统计「以某个音节开头的词有多常用」，给首字母扩边排序。
        KEYS 是前向编码的，只能从头顺着解；block_size 条一块，块头存了首键。
        """
        for b in range(len(self.blocks)):
            for cur, ps, pe in self._block_entries(b):
                ids = struct.unpack_from(f"<{pe - ps}H", self.blob, self.off_postings + 4 + ps * 2)
                yield cur, [(wid, self.word_weight(wid)) for wid in ids]

    def lookup(self, key: tuple[int, ...]) -> list[tuple[int, int]]:
        """返回 [(word_id, weight)]，按词频降序。"""
        if not key or not self.blocks:
            return []

        lo, hi, best = 0, len(self.blocks) - 1, -1
        while lo <= hi:
            mid = (lo + hi) // 2
            if self.blocks[mid][2] <= key:
                best = mid
                lo = mid + 1
            else:
                hi = mid - 1
        if best < 0:
            return []

        for cur, ps, pe in self._block_entries(best):
            if cur == key:
                ids = struct.unpack_from(f"<{pe - ps}H", self.blob, self.off_postings + 4 + ps * 2)
                return [(wid, self.word_weight(wid)) for wid in ids]
            if cur > key:
                break
        return []


# --------------------------------------------------------------------------
# 参考解码器（与固件同一套算法）
# --------------------------------------------------------------------------

class Decoder:
    """维特比解码。single_char_penalty 是「单字词降权」，单位 nat。

    没有它的时候，两个高频字相乘经常压过对应的常用词（明天「在见」而非「再见」，
    「天起」而非「天气」）。真实输入法都有类似惩罚项（Rime 的 translator penalty），
    实测 1.0 nat 就能把这类同音错误压下去。

    initials 扩边让「不完整音节/首字母缩写」也能解码：`nih` 把 `h` 当成首字母展开成
    hao/he/hui…，`weism` 展开成 wei+shen+me。展开只取每个首字母下最常出现的若干个
    音节，并给一条降权，保证全拼路径在并列时优先。
    """

    def __init__(self, d: Dict, max_word_syl: int = 4, single_char_penalty: float = 1.0,
                 initials_expand: int = 12, initials_penalty: float = 0.8):
        self.d = d
        self.max_word_syl = max_word_syl
        self.single_char_penalty = single_char_penalty
        self.initials_expand = initials_expand
        self.initials_penalty = initials_penalty
        self._initial_map: dict[str, list[int]] | None = None
        self._feasible: list[bool] = []

    def _compute_feasible(self, letters: str) -> None:
        """feasible[i]：letters[i..] 能否整个用完整音节拼完。

        它决定「整段要不要允许缩写」：全拼输入全程可行，一个缩写边都不许走，
        否则 `ji`+`n`(eng) 会把「今天」拼成「技能」。只有真的拼不完（nih/weism）
        才放开缩写。
        """
        n = len(letters)
        self._feasible = [False] * (n + 1)
        self._feasible[n] = True
        for pos in range(n - 1, -1, -1):
            maxlen = min(self.d.max_syl_len, n - pos)
            for ln in range(1, maxlen + 1):
                if not self._feasible[pos + ln]:
                    continue
                if letters[pos:pos + ln] in self.d.syl_id:
                    self._feasible[pos] = True
                    break

    def _build_initial_map(self):
        """首字母 → 该字母开头、最有价值的若干音节 id。

        分两张表：

        - 普通位置：按音节在词中任意位置的总权重排。`weism` 的 `s` 要展开成
          shen 而不是 suan。
        - 末位：按**词尾**音节的总权重排。`me`（什么/怎么/这么/那么）几乎不可能
          出现在词首，只按普通位置排永远进不了 `m` 的展开表，`weism` 就拼不出
          「为什么」；而 `nih` 的 `h` 也要靠词尾表才能优先出 和/会/好。

        只按单字词频排会得到 wa/wai/wan 这种字母序，缩写等于没用。
        """
        any_mass: dict[int, float] = {}
        end_mass: dict[int, float] = {}
        for key, hits in self.d.iter_keys():
            if not key:
                continue
            # 权重是「相对最高频词的 log 概率×16」，越负越冷门，所以取负号累加。
            # 取该键下前几个词：既反映常用度，也不让单个超大词独裁。
            w = sum(-h[1] for h in hits[:3])
            for i, sid in enumerate(key):
                any_mass[sid] = any_mass.get(sid, 0.0) + (w * (1.5 if i == 0 else 1.0))
            end_mass[key[-1]] = end_mass.get(key[-1], 0.0) + w

        def rank(mass: dict[int, float], limit: int) -> dict[str, list[int]]:
            buckets: dict[str, list[tuple[float, int]]] = {}
            for sid, w in mass.items():
                buckets.setdefault(self.d.syls[sid][0], []).append((w, sid))
            out: dict[str, list[int]] = {}
            for first, items in buckets.items():
                items.sort(key=lambda x: -x[0])
                out[first] = [sid for _w, sid in items[:limit]]
            return out

        self._initial_map = rank(any_mass, self.initials_expand)
        self._initial_end_map = rank(end_mass, self.initials_expand)

    def _cuts(self, letters: str, pos: int):
        out = []
        if pos >= len(letters):
            return out
        for ln in range(1, min(self.d.max_syl_len, len(letters) - pos) + 1):
            sid = self.d.syl_id.get(letters[pos:pos + ln])
            if sid is not None:
                out.append((sid, ln, 0.0))
        # 首字母扩边只在「当前位置没有任何完整音节」时启用。
        #
        # 这样全拼输入不会被缩写路径污染（nihao 不会冒出 ni+h+a+o 之类的组合），
        # 而 `nih`（尾部半截）、`weism`（混合缩写）这类输入恰好只在不完整的位置
        # 才需要展开，正好落在规则里。
        if out:
            return out
        # 整段能用完整音节拼完时，全局禁用缩写（与 C++ 实现一致）
        if self._feasible and self._feasible[0]:
            return out
        if self._initial_map is None:
            self._build_initial_map()
        # 最后一个字母用「词尾」表：`nih` 的 h 要出 和/会/好，`weism` 的 m 要出 me。
        table = self._initial_end_map if pos + 1 >= len(letters) else self._initial_map
        for sid in table.get(letters[pos], ()):
            out.append((sid, 1, self.initials_penalty))
        return out

    def _edges(self, letters: str, pos: int):
        """(消耗字母数, 音节序列, 累计降权)，覆盖字母多的优先。"""
        edges = []

        def dfs(p: int, seq: tuple[int, ...], pen: float):
            if seq:
                edges.append((p - pos, seq, pen))
            if len(seq) >= self.max_word_syl:
                return
            for sid, ln, extra in self._cuts(letters, p):
                dfs(p + ln, seq + (sid,), pen + extra)

        dfs(pos, (), 0.0)
        # 覆盖字母多的优先；同样覆盖时音节多的优先（长词先出）
        edges.sort(key=lambda e: (-e[0], -len(e[1])))
        return edges

    def decode(self, letters: str, beam: int = 4) -> str:
        """维特比 + 二元语言模型。

        状态是 (位置, 上一个词的 id)；同一位置只保留分数最高的 beam 个前词，
        否则状态会随词数平方膨胀。没有 bigram 时 prev 恒为 -1，退化成普通维特比。
        """
        n = len(letters)
        self._compute_feasible(letters)
        states: list[dict[int, tuple[float, list[int]]]] = [dict() for _ in range(n + 1)]
        states[0][-1] = (0.0, [])

        for pos in range(n):
            if not states[pos]:
                continue
            edges = self._edges(letters, pos)
            for prev, (score, path) in states[pos].items():
                for used, seq, pen in edges:
                    if used == 0:
                        continue
                    end = pos + used
                    bucket = states[end]
                    for wid, w in self.d.lookup(seq):
                        ns = score + w / LOG_SCALE - pen
                        if len(self.d.word_chars(wid)) == 1:
                            ns -= self.single_char_penalty
                        if prev >= 0 and self.d.bigram:
                            ns += self.d.bigram.get((prev, wid), 0) / LOG_SCALE
                        cur = bucket.get(wid)
                        if cur is None or ns > cur[0]:
                            bucket[wid] = (ns, path + [wid])
            # 剪枝：只留分数最高的 beam 个前词
            for pos2 in range(pos + 1, n + 1):
                bucket = states[pos2]
                if len(bucket) > beam:
                    keep = sorted(bucket.items(), key=lambda kv: -kv[1][0])[:beam]
                    states[pos2] = dict(keep)

        if not states[n]:
            return ""
        best = max(states[n].values(), key=lambda v: v[0])
        return "".join(self.d.word_text(wid) for wid in best[1])


# --------------------------------------------------------------------------
# 自测
# --------------------------------------------------------------------------

SAMPLE = [
    ("的", ["de"], 1_200_000), ("我", ["wo"], 900_000), ("你", ["ni"], 800_000),
    ("是", ["shi"], 700_000), ("好", ["hao"], 600_000), ("他", ["ta"], 600_000),
    ("不", ["bu"], 550_000), ("要", ["yao"], 500_000), ("很", ["hen"], 400_000),
    ("想", ["xiang"], 400_000), ("她", ["ta"], 300_000), ("吃", ["chi"], 300_000),
    ("在", ["zai"], 300_000), ("会", ["hui"], 290_000), ("说", ["shuo"], 280_000),
    ("就", ["jiu"], 270_000), ("有", ["you"], 260_000), ("这", ["zhe"], 250_000),
    ("天", ["tian"], 240_000), ("去", ["qu"], 230_000), ("来", ["lai"], 220_000),
    ("人", ["ren"], 210_000), ("看", ["kan"], 200_000), ("饭", ["fan"], 200_000),
    ("个", ["ge"], 190_000), ("们", ["men"], 180_000), ("气", ["qi"], 170_000),
    ("今", ["jin"], 160_000), ("明", ["ming"], 150_000), ("那", ["na"], 150_000),
    ("都", ["dou"], 140_000), ("也", ["ye"], 130_000), ("把", ["ba"], 120_000),
    ("被", ["bei"], 110_000), ("给", ["gei"], 110_000), ("让", ["rang"], 100_000),
    ("对", ["dui"], 100_000), ("从", ["cong"], 95_000), ("到", ["dao"], 95_000),
    ("能", ["neng"], 90_000), ("和", ["he"], 90_000), ("吗", ["ma"], 85_000),
    ("呢", ["ne"], 80_000), ("吧", ["ba"], 80_000), ("啊", ["a"], 75_000),
    ("时候", ["shi", "hou"], 150_000), ("现在", ["xian", "zai"], 140_000),
    ("什么", ["shen", "me"], 130_000), ("怎么", ["zen", "me"], 120_000),
    ("可以", ["ke", "yi"], 120_000), ("知道", ["zhi", "dao"], 110_000),
    ("觉得", ["jue", "de"], 100_000), ("喜欢", ["xi", "huan"], 95_000),
    ("问题", ["wen", "ti"], 90_000), ("东西", ["dong", "xi"], 85_000),
    ("朋友", ["peng", "you"], 80_000), ("老师", ["lao", "shi"], 75_000),
    ("学生", ["xue", "sheng"], 70_000), ("公司", ["gong", "si"], 70_000),
    ("手机", ["shou", "ji"], 65_000), ("电脑", ["dian", "nao"], 60_000),
    ("时间", ["shi", "jian"], 60_000), ("今天", ["jin", "tian"], 200_000),
    ("明天", ["ming", "tian"], 120_000), ("昨天", ["zuo", "tian"], 90_000),
    ("天气", ["tian", "qi"], 110_000), ("很好", ["hen", "hao"], 100_000),
    ("吃饭", ["chi", "fan"], 150_000), ("睡觉", ["shui", "jiao"], 80_000),
    ("工作", ["gong", "zuo"], 90_000), ("学习", ["xue", "xi"], 80_000),
    ("学校", ["xue", "xiao"], 70_000), ("因为", ["yin", "wei"], 120_000),
    ("所以", ["suo", "yi"], 110_000), ("但是", ["dan", "shi"], 110_000),
    ("如果", ["ru", "guo"], 100_000), ("需要", ["xu", "yao"], 90_000),
    ("认为", ["ren", "wei"], 70_000), ("事情", ["shi", "qing"], 80_000),
    ("家人", ["jia", "ren"], 60_000), ("医生", ["yi", "sheng"], 55_000),
    ("医院", ["yi", "yuan"], 55_000), ("商店", ["shang", "dian"], 50_000),
    ("哪里", ["na", "li"], 60_000), ("多少", ["duo", "shao"], 70_000),
    ("一起", ["yi", "qi"], 80_000), ("已经", ["yi", "jing"], 90_000),
    ("还是", ["hai", "shi"], 90_000), ("或者", ["huo", "zhe"], 60_000),
    ("而且", ["er", "qie"], 50_000), ("当然", ["dang", "ran"], 55_000),
    ("其实", ["qi", "shi"], 55_000), ("应该", ["ying", "gai"], 70_000),
    ("可能", ["ke", "neng"], 70_000), ("一定", ["yi", "ding"], 60_000),
    ("非常", ["fei", "chang"], 60_000), ("特别", ["te", "bie"], 55_000),
    ("比较", ["bi", "jiao"], 55_000), ("有点", ["you", "dian"], 50_000),
    ("一点", ["yi", "dian"], 55_000), ("一下", ["yi", "xia"], 60_000),
    ("你好", ["ni", "hao"], 200_000), ("我们", ["wo", "men"], 300_000),
    ("你们", ["ni", "men"], 150_000), ("他们", ["ta", "men"], 150_000),
    ("谢谢", ["xie", "xie"], 80_000), ("再见", ["zai", "jian"], 60_000),
    ("早上好", ["zao", "shang", "hao"], 40_000),
    ("为什么", ["wei", "shen", "me"], 90_000),
    ("没关系", ["mei", "guan", "xi"], 40_000),
    ("对不起", ["dui", "bu", "qi"], 45_000),
]


def _synthetic(n: int, seed: int = 1) -> list[tuple[str, list[str], int]]:
    """造一份「形状像真词库」的数据来量体积：8105 字表 + 412 音节 + 键复用率 0.75。

    只用于算字节数，不能用来验证解码质量。
    """
    rnd = random.Random(seed)
    chars = [chr(0x4E00 + i) for i in range(8105)]
    syls = [f"a{chr(97 + i % 26)}{chr(97 + (i // 26) % 26)}" for i in range(412)]
    key_pool = [[rnd.choice(syls) for _ in range(rnd.choice([1, 2, 2, 2, 3, 3, 4]))]
                for _ in range(max(1, int(n * 0.75)))]
    entries = []
    for i in range(n):
        key = key_pool[rnd.randrange(len(key_pool))]
        entries.append(("".join(rnd.choice(chars) for _ in key), list(key), n - i))
    return entries


def _estimate() -> None:
    print("  用合成词表（8105 字 / 412 音节 / 键复用 0.75）量体积：")
    for target in (20_000, 30_000, 50_000):
        blob = build(_synthetic(target))
        print(f"  {target:>6} 词 → {len(blob) / 1024:6.0f} KB"
              f"（{len(blob) / target:.1f} B/词，含字表等固定开销）")


def selftest() -> int:
    print("[1] 生成 dict.bin（仅内存，不落盘）")
    blob = build(SAMPLE)
    print(f"  {len(blob)} 字节，{len(SAMPLE)} 词")

    print("[2] 校验 + 读取")
    d = Dict(blob)
    assert d.word_text(0), "词条读取失败"
    assert d.lookup((d.syl_id["wo"],)), "单字键查找失败"

    print("[3] 解码")
    dec = Decoder(d)
    cases = {
        "woyaochifan": "我要吃饭",
        "nihao": "你好",
        "jintiantianqihenhao": "今天天气很好",
        "womenyiqichifan": "我们一起吃饭",
        "womenyiqiquchifan": "我们一起去吃饭",
        "wobuzhidao": "我不知道",
        "mingtianzaijian": "明天再见",
    }
    ok = True
    for letters, want in cases.items():
        got = dec.decode(letters)
        if got != want:
            ok = False
        print(f"  {'✓' if got == want else '✗'} {letters:<22} → {got or '(无)':<12} 期望 {want}")

    print("[4] 体积外推")
    _estimate()
    return 0 if ok else 1


def parse_rime_yaml(path: Path, autopy: bool = False) -> list[tuple[str, list[str], int]]:
    """读 Rime 的 .dict.yaml：`...` 之后是 `词<TAB>拼音<TAB>词频`。

    autopy=True 用于无注音词表（如 rime-ice 的 tencent.dict.yaml，只有 `词<TAB>词频`）：
    用 pypinyin 逐词注音。多音字会有一部分注错（「一行」→ yi xing），这类错误
    在整句解码里会被上下文压下去，可以接受。
    """
    out = []
    started = False
    for raw in path.read_text(encoding="utf-8").splitlines():
        if not started:
            if raw.strip() == "...":
                started = True
            continue
        if not raw or raw.startswith("#"):
            continue
        parts = raw.split("\t")
        if autopy and len(parts) == 2:
            text, freq_s = parts[0].strip(), parts[1].strip()
            freq = int(freq_s) if freq_s.isdigit() else 1
            syls = lazy_pinyin(text, style=Style.NORMAL, errors="ignore")
            if not text or not syls or any(not s.isalpha() for s in syls):
                continue
        else:
            if len(parts) < 3:
                continue
            text, code = parts[0].strip(), parts[1].strip()
            freq = int(parts[2]) if parts[2].strip().isdigit() else 1
            syls = code.split()
        if any(len(s) > 8 for s in syls):
            continue
        out.append((text, syls, freq))
    return out


def merge_sources(sources: list[tuple[Path, float, bool]]) -> list[tuple[str, list[str], int]]:
    """把多份词表按「概率质量」合并。

    不同词的权重尺度不一样（字表动辄上千万，词表几万），直接混在一起会让
    单字在整句比较里压倒词。这里按调用方给的 mass 把每份的权重归一到
    同一个总量，再按 (词, 拼音) 去重取大。
    sources: [(路径, 概率质量, 是否自动注音)]
    """
    merged: dict[tuple[str, tuple[str, ...]], int] = {}
    for path, mass, autopy in sources:
        entries = parse_rime_yaml(path, autopy)
        total = sum(e[2] for e in entries) or 1
        scale = mass * 1_000_000_000 / total
        for text, syls, w in entries:
            key = (text, tuple(syls))
            freq = max(1, int(w * scale))
            if merged.get(key, 0) < freq:
                merged[key] = freq
        print(f"  {path.name}: {len(entries)} 条，mass={mass}，缩放 {scale:.6f}")

    out = [(text, list(syls), freq) for (text, syls), freq in merged.items()]
    out.sort(key=lambda e: -e[2])
    return out


def corpus_word_counts(paths: list[Path]) -> tuple[dict[str, int], int]:
    """统计分词语料里的词频，返回 ({词: 次数}, 总词数)。

    语料是「每行一句、词之间空格分隔」，直接按空格切即可。
    """
    counts: dict[str, int] = {}
    total = 0
    for path in paths:
        with path.open(encoding="utf-8") as f:
            for line in f:
                for w in line.split():
                    counts[w] = counts.get(w, 0) + 1
                    total += 1
    return counts, total


def blend_frequencies(entries: list[tuple[str, list[str], int]],
                      counts: dict[str, int], total_tokens: int,
                      lam: float = 0.7) -> list[tuple[str, list[str], int]]:
    """把词表权重和语料词频插值：p = λ·p_语料 + (1-λ)·p_词表。

    词表（rime-ice）的词频是人工调的，会把「上周」这种常用词标得很低；语料统计
    能纠正这一类偏差。插值而不是替换，是为了让语料里没出现的词仍然保留词表里
    的相对次序，不会整片掉到 0。

    只对多字词生效：单字继续用字表频率，否则「的/了/我」这些会把单字概率体系
    整体拉歪。
    """
    if total_tokens == 0:
        return entries
    rime_total = sum(e[2] for e in entries) or 1
    out = []
    for text, syls, freq in entries:
        if len(text) == 1:
            out.append((text, syls, freq))
            continue
        p_rime = freq / rime_total
        p_corpus = counts.get(text, 0) / total_tokens
        p = lam * p_corpus + (1.0 - lam) * p_rime
        out.append((text, syls, max(1, int(p * 1_000_000_000))))
    out.sort(key=lambda e: -e[2])
    return out


def train_bigram(entries: list[tuple[str, list[str], int]], corpus_paths: list[Path],
                 top_n: int = 8000, min_count: int = 2) -> dict[tuple[int, int], int]:
    """从「已分词的对话语料」统计二元词对，返回 {(prev_id, next_id): bonus}。

    语料格式：每行一句，词之间用空格分开（和 jieba 分词输出一致）。可给多份语料，
    流式读，内存里只留词对计数。
    """
    word_id = {text: i for i, (text, _, _) in enumerate(entries)}
    pair_cnt: dict[tuple[str, str], int] = {}
    for corpus_path in corpus_paths:
        with corpus_path.open(encoding="utf-8") as f:
            for line in f:
                words = [w for w in line.strip().split() if w]
                for a, b in zip(words, words[1:]):
                    if a in word_id and b in word_id:
                        pair_cnt[(a, b)] = pair_cnt.get((a, b), 0) + 1

    total_pairs = sum(pair_cnt.values()) or 1
    uni_a: dict[str, int] = {}
    uni_b: dict[str, int] = {}
    for (a, b), c in pair_cnt.items():
        uni_a[a] = uni_a.get(a, 0) + c
        uni_b[b] = uni_b.get(b, 0) + c

    # 用 count 门槛替代 top_n 硬截断。
    #
    # 实测：100 万句语料里有 69 万词对，count>=5 的 8.3 万对。top_n=8000 的硬截断
    # 会把常见搭配全扔掉，只剩 count=2-3 的高 PMI 巧合（「作+妖」「口+鼻」）。
    # 门槛才是对的旋钮：count>=5 既过滤巧合，又保住有消歧价值的搭配。
    scored: list[tuple[float, int, str, str]] = []
    for (a, b), c in pair_cnt.items():
        if c < min_count:
            continue
        pmi = math.log((c / total_pairs) / ((uni_a[a] / total_pairs) * (uni_b[b] / total_pairs)))
        scored.append((pmi, c, a, b))
    scored.sort(key=lambda x: -x[1])   # 按 count 排，保证 top_n 截断时保常见

    bonus: dict[tuple[int, int], int] = {}
    for pmi, c, a, b in scored[:top_n] if top_n else scored:
        bonus[(word_id[a], word_id[b])] = max(1, min(127, int(round(pmi * LOG_SCALE))))
    return bonus


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="dict.bin 生成 / 校验 / 解码原型")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("selftest", help="内置样例自测")

    b = sub.add_parser("build", help="从 Rime yaml 生成 dict.bin")
    b.add_argument("--yaml", action="append", required=True,
                   help="词表路径，可带概率质量：path.dict.yaml:0.75")
    b.add_argument("--limit", type=int, default=50_000,
                   help="词条总数上限；单字表默认全保留，不占这个名额的话用 --no-keep-all-chars")
    b.add_argument("--keep-all-chars", action=argparse.BooleanOptionalAction, default=True,
                   help="单字不参与截断（默认开）")
    b.add_argument("--out", type=Path, required=True)
    b.add_argument("--freq-corpus", action="append", type=Path, default=[],
                   help="分词语料：用它统计的词频和词表权重插值（可多份）")
    b.add_argument("--freq-blend", type=float, default=0.7,
                   help="语料词频的权重 λ（0=纯词表，1=纯语料），默认 0.7")
    b.add_argument("--corpus", action="append", type=Path, default=[],
                   help="分词后的语料，可给多份；给了就一起训练 bigram 打进包里")
    b.add_argument("--bigram-top", type=int, default=8000)
    b.add_argument("--bigram-min-count", type=int, default=2)

    dp = sub.add_parser("decode", help="用 dict.bin 解码一段拼音")
    dp.add_argument("--dict", type=Path, required=True)
    dp.add_argument("--input", required=True)

    args = ap.parse_args(argv)

    if args.cmd == "selftest":
        return selftest()

    if args.cmd == "build":
        sources = []
        for spec in args.yaml:
            path_s, _, tail = spec.rpartition(":")
            if path_s and tail:
                # tail 可以是 "0.85"（概率质量）或 "0.85,autopy"（质量 + 自动注音）
                mass_s, _, flag = tail.partition(",")
                sources.append((Path(path_s), float(mass_s), flag.strip() == "autopy"))
            else:
                sources.append((Path(spec), 1.0, False))
        entries = merge_sources(sources)
        if not entries:
            print("没有解析到词条", file=sys.stderr)
            return 1

        # 用语料词频修正词表权重（rime-ice 的调频会把「上周」这类常用词标得很低）。
        if args.freq_corpus:
            counts, total = corpus_word_counts(args.freq_corpus)
            entries = blend_frequencies(entries, counts, total, args.freq_blend)
            seen = sum(1 for e in entries if len(e[0]) > 1 and counts.get(e[0], 0) > 0)
            print(f"  语料词频：{total} 个词，{len(counts)} 个不同词，命中词表 {seen} 条"
                  f"（λ={args.freq_blend}）")

        # 单字不参与截断：词条按词频砍到 limit 的时候，生僻字会被一刀切掉，
        # 用户打「ni」就只剩常用几十个。8105 字表总量不大（约 8k 条），全保留，
        # 另加的预算由 --limit 吸收。
        if args.keep_all_chars:
            chars = [e for e in entries if len(e[0]) == 1]
            words = [e for e in entries if len(e[0]) > 1][: max(0, args.limit - len(chars))]
            entries = chars + words
        else:
            entries = entries[:args.limit]
        entries.sort(key=lambda e: -e[2])
        bigram = None
        if args.corpus:
            bigram = train_bigram(entries, args.corpus, args.bigram_top, args.bigram_min_count)
            print(f"  bigram: {len(bigram)} 对")
        blob = build(entries, bigram)
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(blob)
        print(f"{len(entries)} 词 → {args.out}"
              f"（{len(blob)} 字节，{len(blob) / len(entries):.1f} B/词）")
        return 0

    if args.cmd == "decode":
        d = Dict(args.dict.read_bytes())
        print(Decoder(d).decode(args.input))
        return 0

    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
