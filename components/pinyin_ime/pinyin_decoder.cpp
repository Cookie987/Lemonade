#include "pinyin_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace esphome {
namespace pinyin_ime {

static constexpr float LOG_SCALE = 16.0f;  // 权重是 Q4.4 定点

PinyinDecoder::PinyinDecoder(const ImeDict &dict) : dict_(dict) {
  this->build_syllable_table_();
  this->build_initial_tables_();
}

namespace {
struct MassAccum {
  const ImeDict *dict;
  float *any;
  float *end;
  /* 音节二元统计：每个「前一个音节」留 IME_SYL_NEXT_SLOTS 个槽，按质量淘汰最小的。*/
  uint32_t *pair_mass;
  uint16_t *pair_succ;
};
/* 遍历键时的回调：累加「音节在词首/词尾的常用度」以及「音节对」的统计。
 * 权重是「相对最高频词的 log 概率 × 16」，越负越冷门，所以取负号累加。
 * 取该键下前 3 个词之和：既反映常用度，也不让单个超大词独裁。*/
void accumulate_mass(const uint16_t *syl, uint8_t len, uint32_t post_start, uint32_t post_count, void *user) {
  auto *acc = static_cast<MassAccum *>(user);
  float w = 0.0f;
  for (uint32_t k = 0; k < post_count && k < 3; k++) {
    /*weight 直接按 word id 读，ImeDict 的 postings 是 u16 数组。*/
    w += -(float) acc->dict->posting_weight(post_start + k);
  }
  for (uint8_t i = 0; i < len; i++) {
    /*词首加权，让缩写第一个字母更偏向「能当词头」的音节。*/
    acc->any[syl[i]] += (i == 0) ? w * 1.5f : w;
  }
  if (len > 0) acc->end[syl[len - 1]] += w;

  /*音节对：(syl[i], syl[i+1])，按词的质量累加。*/
  uint32_t wq = (uint32_t) (w < 0 ? 0 : w);
  for (uint8_t i = 0; i + 1 < len; i++) {
    uint16_t a = syl[i], b = syl[i + 1];
    uint32_t base = (uint32_t) a * IME_SYL_NEXT_SLOTS;
    int slot = -1, victim = 0;
    for (int k = 0; k < IME_SYL_NEXT_SLOTS; k++) {
      if (acc->pair_succ[base + k] == b) {
        slot = k;
        break;
      }
      if (acc->pair_succ[base + k] == 0xFFFF) {
        slot = k;
        acc->pair_succ[base + k] = b;
        break;
      }
      if (acc->pair_mass[base + k] < acc->pair_mass[base + victim]) victim = k;
    }
    if (slot < 0) {
      /*满了：替换掉最小的一格。*/
      slot = victim;
      acc->pair_succ[base + slot] = b;
      acc->pair_mass[base + slot] = 0;
    }
    acc->pair_mass[base + slot] += wq;
  }
}
}  // namespace

void PinyinDecoder::build_initial_tables_() {
  uint16_t n = dict_.syllable_count();
  std::vector<float> any_mass(n, 0.0f), end_mass(n, 0.0f);
  std::vector<uint32_t> pair_mass((size_t) n * IME_SYL_NEXT_SLOTS, 0);
  std::vector<uint16_t> pair_succ((size_t) n * IME_SYL_NEXT_SLOTS, 0xFFFF);
  MassAccum acc{&dict_, any_mass.data(), end_mass.data(), pair_mass.data(), pair_succ.data()};
  dict_.for_each_key(&accumulate_mass, &acc);

  /*把音节对转成条件对数概率：对每个 prev 归一化，再量化成 Q4.4。*/
  syl_next_.assign((size_t) n * IME_SYL_NEXT_SLOTS, SylNext{0xFFFF, 0});
  for (uint16_t a = 0; a < n; a++) {
    uint32_t base = (uint32_t) a * IME_SYL_NEXT_SLOTS;
    uint32_t total = 0;
    for (int k = 0; k < IME_SYL_NEXT_SLOTS; k++) {
      if (pair_succ[base + k] != 0xFFFF) total += pair_mass[base + k];
    }
    if (total == 0) continue;
    for (int k = 0; k < IME_SYL_NEXT_SLOTS; k++) {
      if (pair_succ[base + k] == 0xFFFF) continue;
      float p = (float) pair_mass[base + k] / (float) total;
      float lp = p > 0.0f ? logf(p) : -8.0f;
      int8_t q = (int8_t) (lp * LOG_SCALE);
      if (q < -127) q = -127;
      syl_next_[base + k] = SylNext{pair_succ[base + k], q};
    }
  }

  for (int i = 0; i < 26; i++) {
    this->init_any_[i].count = 0;
    this->init_end_[i].count = 0;
  }

  /*每个字母下按质量取前 N。音节数只有几百，直接插入排序即可。*/
  std::vector<uint16_t> order(n);
  for (int pass = 0; pass < 2; pass++) {
    const std::vector<float> &mass = (pass == 0) ? any_mass : end_mass;
    InitialTable *tables = (pass == 0) ? this->init_any_ : this->init_end_;
    for (int letter = 0; letter < 26; letter++) tables[letter].count = 0;

    for (uint16_t sid = 0; sid < n; sid++) {
      if (mass[sid] <= 0.0f) continue;
      uint8_t len;
      const char *s = dict_.syllable(sid, &len);
      if (len == 0 || s[0] < 'a' || s[0] > 'z') continue;
      InitialTable &t = tables[s[0] - 'a'];
      /*插入排序：保持按质量降序，最多 INITIAL_EXPAND 个。*/
      int pos = t.count;
      if (pos >= INITIAL_EXPAND) {
        if (mass[t.syl[INITIAL_EXPAND - 1]] >= mass[sid]) continue;
        pos = INITIAL_EXPAND - 1;
      }
      else {
        t.count++;
      }
      while (pos > 0 && mass[t.syl[pos - 1]] < mass[sid]) {
        t.syl[pos] = t.syl[pos - 1];
        pos--;
      }
      t.syl[pos] = sid;
    }
  }
}

int8_t PinyinDecoder::syl_next_score(uint16_t prev, uint16_t next) const {
  if (prev >= dict_.syllable_count() || syl_next_.empty()) return 0;
  uint32_t base = (uint32_t) prev * IME_SYL_NEXT_SLOTS;
  for (int k = 0; k < IME_SYL_NEXT_SLOTS; k++) {
    const SylNext &e = syl_next_[base + k];
    if (e.syl == 0xFFFF) break;
    if (e.syl == next) return e.score;
  }
  return 0;
}

void PinyinDecoder::build_syllable_table_() {
  uint16_t n = dict_.syllable_count();
  syl_buckets_.assign(26 * 8, SylBucket{0, 0});
  syl_len_.assign(n, 0);
  syl_text_.assign((size_t) n * 9, 0);
  std::vector<uint16_t> counts(26 * 8, 0);
  for (uint16_t i = 0; i < n; i++) {
    uint8_t len;
    const char *s = dict_.syllable(i, &len);
    if (len == 0 || len > 8 || s[0] < 'a' || s[0] > 'z') continue;
    syl_len_[i] = len;
    memcpy(&syl_text_[(size_t) i * 9], s, len);
    counts[(s[0] - 'a') * 8 + (len - 1)]++;
  }
  uint16_t off = 0;
  for (int b = 0; b < 26 * 8; b++) {
    syl_buckets_[b].offset = off;
    syl_buckets_[b].count = counts[b];
    off = (uint16_t) (off + counts[b]);
  }
  syl_list_.assign(off, 0);
  std::vector<uint16_t> fill(26 * 8, 0);
  for (uint16_t i = 0; i < n; i++) {
    if (syl_len_[i] == 0) continue;
    int b = (syl_text_[(size_t) i * 9] - 'a') * 8 + (syl_len_[i] - 1);
    syl_list_[syl_buckets_[b].offset + fill[b]++] = i;
  }
}

/**
 * DFS 枚举从 pos 起、由合法音节组成的所有序列（长度 1..max_word_syl）。
 * 每找到一个就记一条（end 存绝对终点）。
 */
/**
 * feasible[i] = letters[i..n) 能不能整个用完整音节拼完。
 *
 * 这个判断决定「这一位要不要允许首字母缩写」。规则是：
 *   - 全拼输入（如 jintiantianqihenhao）全程 feasible，一个缩写边都不许走，
 *     否则 `ji`+`neng` 之类会把「今天」拼成「技能」；
 *   - 尾部半截（`nih` 的 h）或缩写（`weism` 的 s/m）在不可行位置才放开，
 *     正好是用户需要展开的地方。
 */
void PinyinDecoder::compute_feasible_(const char *pinyin, int n) const {
  feasible_.assign((size_t) n + 1, 0);
  feasible_[n] = 1;
  for (int pos = n - 1; pos >= 0; pos--) {
    if (pinyin[pos] < 'a' || pinyin[pos] > 'z') continue;
    int maxlen = (n - pos) < MAX_SYL_LEN ? (n - pos) : MAX_SYL_LEN;
    for (int len = 1; len <= maxlen; len++) {
      if (!feasible_[pos + len]) continue;
      const SylBucket &bk = syl_buckets_[(pinyin[pos] - 'a') * 8 + (len - 1)];
      if (bk.count == 0) continue;
      bool hit = false;
      for (uint16_t k = 0; k < bk.count; k++) {
        uint16_t cand = syl_list_[bk.offset + k];
        if (memcmp(&syl_text_[(size_t) cand * 9], pinyin + pos, (size_t) len) == 0) {
          hit = true;
          break;
        }
      }
      if (hit) {
        feasible_[pos] = 1;
        break;
      }
    }
  }
}

void PinyinDecoder::dfs_edges_(const char *pinyin, int pos, int n, uint8_t depth, uint16_t *cur, uint8_t cur_len,
                               uint8_t initials, uint16_t prev_syl, EdgeCand *out, int &cnt, int cap) const {
  if (depth >= max_word_syl_ || cur_len >= 8) return;
  if (pos >= n || pinyin[pos] < 'a' || pinyin[pos] > 'z') return;

  /*先试完整音节；只有当这个位置一个完整音节都不匹配时，才退到首字母展开。
   *这条规则同时覆盖三种输入：全拼（永远走完整音节）、尾部半截（`nih` 的 h）、
   *纯缩写/混缩（`weism` 的 s 和 m），而且不会让全拼路径被缩写组合污染。
   *
   *音节从长到短试：`shang` 必须排在 `sha`/`shan` 之前。边枚举有 256 条上限，
   *按短到长展开时 `sha` 的分支会先把名额占满，`shang` 的边直接生不出来 ——
   *`shangzy` 于是只能解析成「啥你各种一」。*/
  int added = 0;
  int maxlen = (n - pos) < MAX_SYL_LEN ? (n - pos) : MAX_SYL_LEN;
  for (int len = maxlen; len >= 1; len--) {
    const SylBucket &bk = syl_buckets_[(pinyin[pos] - 'a') * 8 + (len - 1)];
    if (bk.count == 0) continue;
    uint16_t sid = 0xFFFF;
    for (uint16_t k = 0; k < bk.count; k++) {
      uint16_t cand = syl_list_[bk.offset + k];
      if (memcmp(&syl_text_[(size_t) cand * 9], pinyin + pos, (size_t) len) == 0) {
        sid = cand;
        break;
      }
    }
    if (sid == 0xFFFF) continue;
    added++;
    cur[cur_len] = sid;
    if (cnt < cap) {
      out[cnt].syl_len = (uint8_t) (cur_len + 1);
      out[cnt].end = pos + len;
      out[cnt].initials = initials;
      memcpy(out[cnt].syl, cur, (cur_len + 1) * 2);
      cnt++;
    }
    dfs_edges_(pinyin, pos + len, n, (uint8_t) (depth + 1), cur, (uint8_t) (cur_len + 1), initials, sid, out, cnt, cap);
  }

  if (added > 0) return;

  /*整段输入能用完整音节拼完时，全局禁用缩写。
   *
   *只看当前位不够：`jintiantian…` 在 `ji` 之后的位置 2 确实拼不下去，逐位置判断
   *会放行缩写，把 `ji`+`n`(eng) 拼成「技能」，压过正确路径 `jin`+`tian`。
   *按「整段可行」判断就干净了：全拼输入一个缩写边都不走，只有真的拼不完
   *（`nih`、`weism`、`wsm`）才放开。*/
  if (!feasible_.empty() && feasible_[0]) return;

  /*候选从「上一个音节的后继」里取：`shang` 后面的 z 只有 zhou（上周）、zhi、zhe
   *这些真正出现在词里的搭配才值得试，全表按全局词频排永远把「这」顶在最前。
   *后继不够时再用全局表补齐（首字母必须匹配）。没有上下文时只能退化到全局表。*/
  bool last = (pos + 1 >= n);
  const InitialTable &t = last ? this->init_end_[pinyin[pos] - 'a'] : this->init_any_[pinyin[pos] - 'a'];
  uint8_t limit = last ? t.count : (t.count < 6 ? t.count : 6);

  uint16_t cands[INITIAL_EXPAND * 2 + 4];
  int8_t ctxs[INITIAL_EXPAND * 2 + 4];
  uint8_t nc = 0;

  if (prev_syl != 0xFFFF && !syl_next_.empty()) {
    uint32_t base = (uint32_t) prev_syl * IME_SYL_NEXT_SLOTS;
    for (int k = 0; k < IME_SYL_NEXT_SLOTS; k++) {
      const SylNext &e = syl_next_[base + k];
      if (e.syl == 0xFFFF) break;
      if (syl_text_[(size_t) e.syl * 9] != pinyin[pos]) continue;
      bool dup = false;
      for (uint8_t j = 0; j < nc; j++) {
        if (cands[j] == e.syl) {
          dup = true;
          break;
        }
      }
      if (!dup && nc < sizeof(cands) / sizeof(cands[0])) {
        cands[nc] = e.syl;
        ctxs[nc] = e.score;
        nc++;
      }
    }
  }

  for (uint8_t k = 0; k < t.count && nc < sizeof(cands) / sizeof(cands[0]); k++) {
    bool dup = false;
    for (uint8_t j = 0; j < nc; j++) {
      if (cands[j] == t.syl[k]) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      cands[nc] = t.syl[k];
      ctxs[nc] = (prev_syl == 0xFFFF) ? 0 : syl_next_score(prev_syl, t.syl[k]);
      nc++;
    }
  }

  /*后继在前（按条件概率排），其余按全局表顺序；只取前 limit 个。*/
  for (int i = 0; i < nc && i < limit; i++) {
    uint16_t sid = cands[i];
    cur[cur_len] = sid;
    if (cnt < cap) {
      out[cnt].syl_len = (uint8_t) (cur_len + 1);
      out[cnt].end = pos + 1;
      out[cnt].initials = (uint8_t) (initials + 1);
      memcpy(out[cnt].syl, cur, (cur_len + 1) * 2);
      cnt++;
    }
    dfs_edges_(pinyin, pos + 1, n, (uint8_t) (depth + 1), cur, (uint8_t) (cur_len + 1), (uint8_t) (initials + 1), sid,
               out, cnt, cap);
  }
  (void) ctxs;
}

int PinyinDecoder::enumerate_edges_(const char *pinyin, int pos, int n, uint16_t prev_syl, Edge *edges, int max) const {
  /*先填满候选区再排序截断：边填边截会把排在后面的「weism → me」这类组合漏掉。
   *缓冲区是成员而不是 static，避免和 candidates() 的重入互相踩。*/
  int cnt = 0;
  uint16_t cur[8];
  dfs_edges_(pinyin, pos, n, 0, cur, 0, 0, prev_syl, edge_tmp_, cnt, MAX_EDGE_CANDS);

  /*覆盖字母多的优先（缩写路径覆盖少，全拼永远排前面）；同样覆盖时音节多的优先。*/
  std::stable_sort(edge_tmp_, edge_tmp_ + cnt, [](const EdgeCand &a, const EdgeCand &b) {
    if (a.end != b.end) return a.end > b.end;
    if (a.syl_len != b.syl_len) return a.syl_len > b.syl_len;
    return a.initials < b.initials;
  });
  int out = 0;
  for (int i = 0; i < cnt && out < max; i++) {
    edges[out].used_letters = (uint8_t) (edge_tmp_[i].end - pos);
    edges[out].syl_len = edge_tmp_[i].syl_len;
    edges[out].initials = edge_tmp_[i].initials;
    memcpy(edges[out].syl, edge_tmp_[i].syl, edge_tmp_[i].syl_len * 2);
    out++;
  }
  return out;
}

bool PinyinDecoder::run_beam_(const char *pinyin, std::vector<std::vector<State>> &states) const {
  int n = (int) strlen(pinyin);
  if (n == 0 || n > MAX_PINYIN) return false;
  this->compute_feasible_(pinyin, n);
  states.assign(n + 1, {});
  State origin{};
  origin.score = 0.0f;
  origin.prev_word = -1;
  origin.prev_pos = -1;
  origin.prev_idx = -1;
  origin.word = NO_WORD;
  origin.last_syl = 0xFFFF;
  origin.syl_len = 0;
  origin.initials = 0;
  states[0].push_back(origin);

  for (int pos = 0; pos < n; pos++) {
    if (states[pos].empty()) continue;

    /*边枚举是这一步最贵的一环（DFS + 上限 256 条）。首字母展开要按「这个词的
     *末音节」排序（`shang` 之后先试 周 还是 这），所以含缩写的边与状态有关；
     *但只要这个位置**有完整音节可走**，DFS 在缩写分支之前就返回了，边和上下文
     *无关，可以只生成一次给所有状态复用。全拼输入因此回到每个位置枚举一次
     *（原来是 beam 倍），这是长输入卡顿的主因。*/
    bool ctx = this->needs_syllable_context_(pinyin, pos, n);
    Edge *shared = nullptr;
    int shared_cnt = 0;
    if (!ctx) {
      shared = this->edge_list_();
      shared_cnt = enumerate_edges_(pinyin, pos, n, 0xFFFF, shared, MAX_EDGES_LIVE);
    }

    for (int s = 0; s < (int) states[pos].size(); s++) {
      const State &st = states[pos][s];
      Edge *edges = shared;
      int ec = shared_cnt;
      if (ctx) {
        edges = this->edge_list_();
        ec = enumerate_edges_(pinyin, pos, n, st.last_syl, edges, MAX_EDGES_LIVE);
      }
      for (int e = 0; e < ec; e++) {
        const Edge &ed = edges[e];
        int end = pos + ed.used_letters;
        /*整段输入正好是一个音节：把同音字全放出来（含生僻字），
         *否则 top_k 只会给前几个常用字，用户想找的字永远看不到。*/
        int want = (pos == 0 && end == n && ed.syl_len == 1) ? SINGLE_SYL_CANDIDATES : top_k_;
        uint32_t ids[SINGLE_SYL_CANDIDATES];
        int cnt = dict_.lookup(ed.syl, ed.syl_len, ids, want);
        for (int k = 0; k < cnt; k++) {
          uint32_t wid = ids[k];
          /*完整音节覆盖的字母加分、缩写扣分：缩写不许把长音节的字母抢走。*/
          float score = st.score + dict_.word_weight(wid) / LOG_SCALE
                        - INITIAL_PENALTY * (float) ed.initials
                        + FULL_LETTER_BONUS * (float) (ed.used_letters - ed.initials);
          /*缩写拼出来的多字词优先：`shangzy` 里 `只有`（两个首字母）比 `这`+`一`
           *两个独立单字更可能是用户要的。只对 ≥2 个首字母生效，避免影响全拼。*/
          if (ed.initials >= 2 && dict_.word_char_count(wid) >= 2) {
            score += WORD_FROM_INITIALS_BONUS;
          }
          if (dict_.word_char_count(wid) == 1) score -= single_char_penalty_;
          if (st.prev_word >= 0) score += dict_.bigram((uint32_t) st.prev_word, wid) / LOG_SCALE;
          /*音节二元：上一个词的末音节 → 本词的第一个音节。缩写场景下这一步决定
           *`shang` 之后该展开成 zhou（上周）还是 zhe（上这），比全局字频准得多。*/
          if (st.last_syl != 0xFFFF) {
            score += SYL_BIGRAM_WEIGHT * (float) syl_next_score(st.last_syl, ed.syl[0]) / LOG_SCALE;
          }
          auto &bucket = states[end];
          /*同一前词只留分数最高的路径（和 Python 版一致：bucket 的 key 是 wid）。*/
          bool found = false;
          for (auto &ex : bucket) {
            if (ex.prev_word == (int32_t) wid) {
              if (ex.score < score) {
                ex.score = score;
                ex.prev_pos = (int16_t) pos;
                ex.prev_idx = (int16_t) s;
                ex.last_syl = ed.syl[ed.syl_len - 1];
                ex.syl_len = ed.syl_len;
                ex.initials = ed.initials;
                memcpy(ex.syl, ed.syl, (size_t) ed.syl_len * 2);
              }
              found = true;
              break;
            }
          }
          if (!found) {
            State st{};
            st.score = score;
            st.prev_word = (int32_t) wid;
            st.prev_pos = (int16_t) pos;
            st.prev_idx = (int16_t) s;
            st.word = wid;
            st.last_syl = ed.syl[ed.syl_len - 1];
            st.syl_len = ed.syl_len;
            st.initials = ed.initials;
            memcpy(st.syl, ed.syl, (size_t) ed.syl_len * 2);
            bucket.push_back(st);
          }
        }
      }
    }
    /*剪枝：每个终点位置只留 beam 个最好的前词。*/
    for (int p2 = pos + 1; p2 <= n; p2++) {
      auto &b = states[p2];
      if ((int) b.size() > beam_) {
        std::partial_sort(b.begin(), b.begin() + beam_, b.end(),
                          [](const State &a, const State &c) { return a.score > c.score; });
        b.resize(beam_);
      }
    }
  }
  return !states[n].empty();
}

void PinyinDecoder::trace_(const std::vector<std::vector<State>> &states, int pos, int idx,
                           DecodeResult &out) const {
  out.words.clear();
  out.syl_letters.clear();
  out.text.clear();
  out.score = states[pos][idx].score;

  /*回溯收集词与音节信息，再反过来拼。*/
  struct Step {
    uint32_t word;
    uint16_t syl[4];
    uint8_t syl_len;
    uint8_t initials;
  };
  std::vector<Step> rev;
  int p = pos, i = idx;
  while (p > 0 && i >= 0) {
    const State &st = states[p][i];
    if (st.word == NO_WORD) break;
    Step s{};
    s.word = st.word;
    s.syl_len = st.syl_len;
    s.initials = st.initials;
    memcpy(s.syl, st.syl, (size_t) st.syl_len * 2);
    rev.push_back(s);
    p = st.prev_pos;
    i = st.prev_idx;
  }

  char buf[64];
  for (size_t k = 0; k < rev.size(); k++) {
    const Step &s = rev[rev.size() - 1 - k];
    size_t w = dict_.word_text(s.word, buf, sizeof(buf));
    out.text.append(buf, w);
    out.words.push_back(s.word);

    /*把「这个词消耗了几个字母」拆到音节级：前面若干是完整音节，各占自己的拼写
     *长度；末尾 `initials` 个是首字母缩写，各只占 1 个字母。这样 `nih` → ni'h、
     *`jintian` → jin'tian、`nier` → ni'er 都能画对，而且和实际选词一致。*/
    uint8_t full = (uint8_t) (s.syl_len - s.initials);
    for (uint8_t q = 0; q < s.syl_len; q++) {
      out.syl_letters.push_back(q < full ? syl_len_[s.syl[q]] : 1);
    }
  }
}

bool PinyinDecoder::decode(const char *pinyin, DecodeResult &result) const {
  std::vector<std::vector<State>> states;
  if (!run_beam_(pinyin, states)) return false;
  int n = (int) strlen(pinyin);
  const auto &fin = states[n];
  int best = 0;
  for (int i = 1; i < (int) fin.size(); i++) {
    if (fin[i].score > fin[best].score) best = i;
  }
  trace_(states, n, best, result);
  return true;
}

void PinyinDecoder::segment(const char *pinyin, std::string &out) const {
  out.clear();
  int n = (int) strlen(pinyin);
  int pos = 0;
  bool first = true;
  while (pos < n) {
    if (pinyin[pos] < 'a' || pinyin[pos] > 'z') {
      /*非字母（理论上不会出现）原样带过去，不再切分。*/
      if (!first) out.push_back('\'');
      out.append(pinyin + pos);
      break;
    }
    /*最长匹配：xian 显示成 xian 而不是 xi'an，和真实输入法的切分习惯一致。*/
    int best = 0;
    int maxlen = (n - pos) < MAX_SYL_LEN ? (n - pos) : MAX_SYL_LEN;
    for (int len = maxlen; len >= 1; len--) {
      const SylBucket &bk = syl_buckets_[(pinyin[pos] - 'a') * 8 + (len - 1)];
      if (bk.count == 0) continue;
      bool hit = false;
      for (uint16_t k = 0; k < bk.count; k++) {
        uint16_t cand = syl_list_[bk.offset + k];
        if (memcmp(&syl_text_[(size_t) cand * 9], pinyin + pos, (size_t) len) == 0) {
          hit = true;
          break;
        }
      }
      if (hit) {
        best = len;
        break;
      }
    }
    if (best == 0) {
      /*这一位起不了音节：剩下的字母按首字母缩写用，每个字母各成一段
       *（`shangzy` 显示 shang'z'y）。整段尾巴粘在一起会让用户以为
       *「zy」是一个整体，也看不出 IME 打算怎么展开。*/
      for (; pos < n; pos++) {
        if (!first) out.push_back('\'');
        out.push_back(pinyin[pos]);
        first = false;
      }
      break;
    }
    if (!first) out.push_back('\'');
    out.append(pinyin + pos, (size_t) best);
    first = false;
    pos += best;
  }
}

bool PinyinDecoder::format_preedit(const char *pinyin, const DecodeResult &r, std::string &out) const {
  out.clear();
  if (r.syl_letters.empty()) return false;
  size_t n = strlen(pinyin);

  /*整段就是一个音节时不画边界：候选这时候以同音字开头（`chuo` → 戳），
   *显示成 `chu'o` 会和候选对不上。*/
  if (this->whole_syllable_(pinyin, (int) n) != 0xFFFF) {
    out.assign(pinyin);
    return true;
  }

  size_t pos = 0;
  size_t covered = 0;
  for (uint8_t len : r.syl_letters) covered += len;
  if (covered != n) return false;
  bool first = true;
  for (uint8_t len : r.syl_letters) {
    if (!first) out.push_back('\'');
    out.append(pinyin + pos, len);
    pos += len;
    first = false;
  }
  return !out.empty();
}

bool PinyinDecoder::preedit(const char *pinyin, std::string &out) const {
  out.clear();
  DecodeResult r;
  if (decode(pinyin, r) && format_preedit(pinyin, r, out)) return true;
  /*解不完整（尾部半截、纯缩写）：退回最长匹配，至少把能切的切开。*/
  segment(pinyin, out);
  return !out.empty();
}

uint16_t PinyinDecoder::whole_syllable_(const char *pinyin, int n) const {
  if (n < 1 || n > MAX_SYL_LEN || pinyin[0] < 'a' || pinyin[0] > 'z') return 0xFFFF;
  const SylBucket &bk = syl_buckets_[(pinyin[0] - 'a') * 8 + (n - 1)];
  for (uint16_t k = 0; k < bk.count; k++) {
    uint16_t cand = syl_list_[bk.offset + k];
    if (memcmp(&syl_text_[(size_t) cand * 9], pinyin, (size_t) n) == 0) return cand;
  }
  return 0xFFFF;
}

bool PinyinDecoder::needs_syllable_context_(const char *pinyin, int pos, int n) const {
  /*和 dfs_edges_ 的判定保持一致：这个位置只要有任何一个完整音节，
   *DFS 就会在 `if (added > 0) return;` 处返回，根本走不到缩写分支，
   *边自然与「上一个音节」无关。*/
  int maxlen = (n - pos) < MAX_SYL_LEN ? (n - pos) : MAX_SYL_LEN;
  for (int len = maxlen; len >= 1; len--) {
    const SylBucket &bk = syl_buckets_[(pinyin[pos] - 'a') * 8 + (len - 1)];
    if (bk.count == 0) continue;
    for (uint16_t k = 0; k < bk.count; k++) {
      uint16_t cand = syl_list_[bk.offset + k];
      if (memcmp(&syl_text_[(size_t) cand * 9], pinyin + pos, (size_t) len) == 0) return false;
    }
  }
  /*没有完整音节：这里会进缩写分支，而且缩写展开依赖上一个音节。*/
  return true;
}

int PinyinDecoder::candidates(const char *pinyin, std::vector<std::string> &out, int max,
                            DecodeResult *best) const {
  out.clear();
  if (max <= 0) return 0;
  int n = (int) strlen(pinyin);

  std::vector<std::string> seen;
  auto push = [&](const std::string &s) -> bool {
    for (auto &x : seen) {
      if (x == s) return false;
    }
    seen.push_back(s);
    out.push_back(s);
    return (int) out.size() < max;
  };

  /*整段输入正好是一个音节：先把**这个音节的所有同音字**列出来。
   *
   *这一步不能少：`chuo` 既是一个音节、也能切成 `chu`+`o`，而「出哦」这种切法
   *靠词频会压过所有单字；不特判的话「戳」这种冷门字永远进不了候选（用户反馈
   *就是打不出「戳」）。真实输入法同样把单音节的同音字排在前面。*/
  uint16_t whole = this->whole_syllable_(pinyin, n);
  if (whole != 0xFFFF) {
    uint32_t ids[SINGLE_SYL_CANDIDATES];
    int cnt = dict_.lookup(&whole, 1, ids, SINGLE_SYL_CANDIDATES);
    char buf[64];
    for (int k = 0; k < cnt && (int) out.size() < max; k++) {
      size_t w = dict_.word_text(ids[k], buf, sizeof(buf));
      if (w == 0) continue;
      std::string s(buf, w);
      push(s);
    }
  }

  std::vector<std::vector<State>> states;
  if (!run_beam_(pinyin, states)) return (int) out.size();
  const auto &fin = states[n];
  if (fin.empty()) return (int) out.size();

  /*1) 终点处的 beam 条路径，按分数降序。*/
  std::vector<int> order(fin.size());
  for (size_t i = 0; i < fin.size(); i++) order[i] = (int) i;
  std::sort(order.begin(), order.end(), [&](int a, int b) { return fin[a].score > fin[b].score; });

  DecodeResult r;
  for (int oi = 0; oi < (int) order.size() && (int) out.size() < max; oi++) {
    trace_(states, n, order[oi], r);
    /*最优路径顺手交给调用方：上层要拿它画预编辑，不必再跑一遍 beam。*/
    if (best != nullptr && oi == 0) *best = r;
    if (!r.text.empty() && !push(r.text)) break;
  }
  if (best != nullptr && best->words.empty() && !fin.empty()) trace_(states, n, order[0], *best);
  if (fin.empty()) return (int) out.size();

  /*2) 最优路径的最后一个词换成同音的其他词（最常用的「改最后一个词」）。
   *如果整段就是一个音节，这里就是「同音字列表」——生僻字靠这一步才能被看到。*/
  const State &last = fin[order[0]];
  int last_pos = last.prev_pos < 0 ? 0 : last.prev_pos;
  /*回溯到 last_pos 之前的前缀（可能与最优路径不同，但取最优路径的前缀即可）。*/
  DecodeResult prefix;
  if (last_pos > 0) trace_(states, last_pos, last.prev_idx, prefix);

  Edge *edges = this->edge_list_();
  int ec = enumerate_edges_(pinyin, last_pos, n, 0xFFFF, edges, MAX_EDGES_LIVE);
  for (int e = 0; e < ec && (int) out.size() < max; e++) {
    if (last_pos + edges[e].used_letters != n) continue;
    int want = (last_pos == 0 && edges[e].syl_len == 1) ? (int) SINGLE_SYL_CANDIDATES : top_k_;
    uint32_t ids[SINGLE_SYL_CANDIDATES];
    int cnt = dict_.lookup(edges[e].syl, edges[e].syl_len, ids, want);
    for (int k = 0; k < cnt && (int) out.size() < max; k++) {
      if (ids[k] == last.word) continue;
      char buf[64];
      std::string s = prefix.text;
      size_t w = dict_.word_text(ids[k], buf, sizeof(buf));
      s.append(buf, w);
      if (!s.empty()) push(s);
    }
  }
  return (int) out.size();
}

}  // namespace pinyin_ime
}  // namespace esphome


