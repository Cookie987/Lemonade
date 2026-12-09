#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ime_dict.h"

namespace esphome {
namespace pinyin_ime {

/** 每个音节最多记几个后继音节。
 * 取 24 而不是 8：查询时还要按首字母过滤，只留 8 个的话 s 开头的后继
 * 往往只剩两三个，shen（为什么）这种就进不了表。414 × 24 × 3B ≈ 30KB。 */
constexpr int IME_SYL_NEXT_SLOTS = 24;

/** 一个解码结果：上屏文本 + 组成它的词 id（学习时要用）。 */
struct DecodeResult {
  std::string text;
  std::vector<uint32_t> words;
  /** 每个音节消耗的字母数，按解码路径的顺序。预编辑区按它画分词边界，
   *保证「显示的分词」和「实际选中的词」是同一件事。 */
  std::vector<uint8_t> syl_letters;
  float score{0.0f};
};

/**
 * 拼音整句解码器：音节切分 + 二元语言模型的 beam 维特比。
 *
 * 算法与 tools/ime/ime_dict.py 的 Decoder 完全一致（那边是参照实现，改这里
 * 之前先在那边跑 eval 看效果），输出可以直接对拍。
 *
 * 状态是 (位置, 上一个词 id)，同一位置只保留分数最高的 beam 个前词。
 * 没有 bigram 时 prev 恒为 -1，退化成普通维特比。
 */
class PinyinDecoder {
 public:
  explicit PinyinDecoder(const ImeDict &dict);

  /** 单字词的降权（nat）。两个高频字相乘经常压过对应的常用词，1.0 够用。 */
  void set_single_char_penalty(float p) { single_char_penalty_ = p; }
  void set_beam_width(int w) { beam_ = w; }
  /** 每个位置每条边最多取多少候选词。 */
  void set_top_k(int k) { top_k_ = k; }
  void set_max_word_syl(int n) { max_word_syl_ = n; }

  /**
   * 解码一段拼音，返回整句最优路径。
   * 返回 false 表示整段无法完整匹配（比如尾部是不完整音节），result 不变。
   */
  bool decode(const char *pinyin, DecodeResult &result) const;

  /**
   * 列出候选（整句替换项，best first）。候选来自终点处的 beam 条路径，再把
   * 最优路径的最后一个词换成同音的其他词。每个候选都是完整覆盖整段拼音的
   * 句子，因为候选条上点一下就是整句上屏。
   * @return 实际写入 out 的个数
   */
  int candidates(const char *pinyin, std::vector<std::string> &out, int max,
                 DecodeResult *best = nullptr) const;

  /**
   * 把拼音按音节切开、用单引号连起来，供预编辑区显示（jintian → jin'tian）。
   * 单引号是中文输入法惯用的隔音符号；切不动的尾巴原样留在最后一段。
   */
  void segment(const char *pinyin, std::string &out) const;

  /**
   * 预编辑区要显示的文本：优先用**实际解码路径**的分词边界
   * （`nier` 解成 ni|er 就显示 ni'er，和候选「你而」一致）；
   * 解不出来（尾部半截、纯缩写）时才退回到 `segment()` 的最长匹配。
   */
  bool preedit(const char *pinyin, std::string &out) const;

  /** 用已有的解码结果拼预编辑文本，省掉再跑一遍 beam。 */
  bool format_preedit(const char *pinyin, const DecodeResult &r, std::string &out) const;

 private:
  static constexpr int MAX_PINYIN = 64;
  static constexpr int MAX_SYL_LEN = 6;
  static constexpr int MAX_EDGES = 64;
  /** 缩写输入真正参与打分的边数上限（堆上分配，别放栈里）。 */
  static constexpr int MAX_EDGES_LIVE = 256;
  /** 枚举阶段先填这么多候选，排序后再截到 MAX_EDGES（边填边截会漏掉排后面的好组合）。 */
  static constexpr int MAX_EDGE_CANDS = 256;
  static constexpr uint32_t NO_WORD = 0xFFFFFFFFu;
  /** 首字母每个字母最多展开成几个音节。 */
  static constexpr int INITIAL_EXPAND = 16;
  /** 每用一次首字母缩写扣的分（nat），保证全拼路径并列时优先。 */
  static constexpr float INITIAL_PENALTY = 0.8f;
  /** 每个字母由「完整音节」消化的加分（nat）。缩写不能把本该属于长音节的字母抢走：shangzy 应该按 shang+z+y 解析，而不是 sha+n+g+z+y。 */
  static constexpr float FULL_LETTER_BONUS = 1.5f;
  /** 用 ≥2 个首字母拼出的多字词额外加分（nat）。缩写场景下用户多半想要整词：shangzy 的 只有 比 这+一 更可信。 */
  static constexpr float WORD_FROM_INITIALS_BONUS = 2.0f;
  /** 音节二元模型的权重：让「上一个音节」决定下一个音节该往哪展开
   *（`shang` 后面该跟 zhou 还是 zhe，靠词库统计而不是全局字频）。 */
  static constexpr float SYL_BIGRAM_WEIGHT = 0.0f;  // 实测 1.0 会让整句掉 1 个点，暂只用于展开排序
  /** 整段输入正好是一个音节时，候选里放多少个同音字（含生僻字）。 */
  static constexpr int SINGLE_SYL_CANDIDATES = 40;

  struct Edge {
    uint8_t used_letters;  // 相对边起点的字母数
    uint8_t syl_len;
    uint16_t syl[8];
    uint8_t initials;      // 这条边里用了几次首字母缩写
  };
  struct EdgeCand {
    uint16_t syl[8];
    uint8_t syl_len;
    int end;  // 绝对终点
    uint8_t initials;
  };
  struct State {
    float score;
    int32_t prev_word;   // 上一个词 id，-1 = 还没有词
    int16_t prev_pos;    // 前驱节点的位置，-1 = 起点
    int16_t prev_idx;    // 前驱节点在 states[prev_pos] 里的下标
    uint32_t word;       // 到达本节点所用的词，NO_WORD = 起点
    uint16_t last_syl;   // 这个词的最后一个音节，给音节二元模型用
    /*到达本节点所用的音节序列。预编辑区要按它画分词边界（`jintian` →
     *jin'tian），但又不能为了显示重新枚举一遍边（结果可能不一致），
     *所以直接随状态记下来。max_word_syl_ 默认 4，这里按 4 开。*/
    uint16_t syl[4];
    uint8_t syl_len;
    uint8_t initials;    // 其中几个是首字母缩写（各只占 1 个字母）
  };
  /** 某个音节的后继音节表项。 */
  struct SylNext {
    uint16_t syl;
    int8_t score;  // 条件对数概率，Q4.4
  };
  /** 某个首字母能展开成的音节，按「该音节多见于词首/词尾」排序。 */
  struct InitialTable {
    uint16_t syl[INITIAL_EXPAND];
    uint8_t count;
  };

  void build_syllable_table_();
  void build_initial_tables_();
  /** 音节 prev 后面接 next 的条件对数概率（Q4.4），没有记录时返回 0。 */
  int8_t syl_next_score(uint16_t prev, uint16_t next) const;
  /** 取边缓冲（堆上，惰性分配）；缩写输入最多 MAX_EDGES_LIVE 条。 */
  Edge *edge_list_() const {
    if (edges_buf_.size() < MAX_EDGES_LIVE) edges_buf_.resize(MAX_EDGES_LIVE);
    return edges_buf_.data();
  }
  /** 算出 feasible[i]：letters[i..n) 能否整个用「完整音节」拼完。 */
  void compute_feasible_(const char *pinyin, int n) const;
  void dfs_edges_(const char *pinyin, int pos, int n, uint8_t depth, uint16_t *cur, uint8_t cur_len,
                  uint8_t initials, uint16_t prev_syl, EdgeCand *out, int &cnt, int cap) const;
  int enumerate_edges_(const char *pinyin, int pos, int n, uint16_t prev_syl, Edge *edges, int max) const;
  /** 这个位置的首字母展开是否需要「上一个音节」的上下文（没有完整音节可走时为真）。 */
  bool needs_syllable_context_(const char *pinyin, int pos, int n) const;
  /** 整段是否恰好是一个音节，返回音节 id（否则 0xFFFF）。 */
  uint16_t whole_syllable_(const char *pinyin, int n) const;
  bool run_beam_(const char *pinyin, std::vector<std::vector<State>> &states) const;
  void trace_(const std::vector<std::vector<State>> &states, int pos, int idx, DecodeResult &out) const;

  const ImeDict &dict_;
  float single_char_penalty_ = 1.0f;
  int beam_ = 4;
  int top_k_ = 8;   // 实测 8 是拐点：再多正确率不涨，只烧 CPU
  int max_word_syl_ = 4;

  /*音节快查表：按（首字母, 长度）分桶的音节 id 列表，避免每次按键都线性扫 412 个音节。*/
  struct SylBucket {
    uint16_t offset;
    uint16_t count;
  };
  std::vector<SylBucket> syl_buckets_;     // [26 * 8]
  std::vector<uint16_t> syl_list_;
  std::vector<uint8_t> syl_len_;           // 每个音节的字母长度
  std::vector<char> syl_text_;             // 每个音节的拼写（定长 9 字节）
  /** 首字母展开表：普通位置用 any，整段最后一个字母用 end（`me` 只出现在词尾）。 */
  InitialTable init_any_[26];
  InitialTable init_end_[26];
  /** 音节二元表：syl_next_[prev * SYL_NEXT_SLOTS + k]。 */
  std::vector<SylNext> syl_next_;  // IME_SYL_NEXT_SLOTS 项/音节
  /** 每次 decode 前算一次：后缀能否用完整音节拼完。true 的位置不许走缩写。 */
  mutable std::vector<uint8_t> feasible_;
  /** 枚举边的临时缓冲（成员而非 static：candidates() 里会二次调用，避免互相踩）。 */
  mutable EdgeCand edge_tmp_[MAX_EDGE_CANDS];
  mutable std::vector<Edge> edges_buf_;   // MAX_EDGES_LIVE 个，堆上
};

}  // namespace pinyin_ime
}  // namespace esphome
