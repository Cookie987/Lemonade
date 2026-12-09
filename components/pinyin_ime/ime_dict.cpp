#include "ime_dict.h"

#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esphome/core/log.h"

namespace esphome {
namespace pinyin_ime {

static const char *const TAG = "pinyin_ime.dict";

namespace {
constexpr uint32_t MAGIC = 0x444D494C;  // "LIMD" little-endian
constexpr uint16_t VERSION = 1;
constexpr uint16_t HEADER_SIZE = 64;
constexpr uint8_t MAX_KEY_SYL = 8;
constexpr uint32_t BLOCK_HDR_SIZE = 4 + 4 + 1 + MAX_KEY_SYL * 2;  // key_start, key_off, len, first_key[]
constexpr uint32_t SYL_ENTRY_SIZE = 9;                             // u8 len + char[8]

/**
 * 标准 CRC-32（reflected，poly 0xEDB88320，init/final 都是 0xFFFFFFFF），
 * 和 Python 的 zlib.crc32 一致。不用 esp_crc32_le 是因为它的初值/终值约定
 * 与 zlib 不同，容易对不上；1MB 用半字节表大约 30ms，只在装载时跑一次。
 */
uint32_t crc32_begin() { return 0xFFFFFFFFu; }

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  static const uint32_t table[16] = {
      0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
      0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
  };
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    crc = (crc >> 4) ^ table[crc & 0x0F];
    crc = (crc >> 4) ^ table[crc & 0x0F];
  }
  return crc;
}

uint32_t crc32_end(uint32_t crc) { return crc ^ 0xFFFFFFFFu; }

uint32_t crc32_std(const uint8_t *data, size_t len) {
  return crc32_end(crc32_update(crc32_begin(), data, len));
}
}  // namespace

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t) (p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
/*页面/块头的偏移字段不保证 4 字节对齐（比如页表从 section+6 开始），所以写也要按字节，
 *不能用 *(uint32_t*)p = v —— Xtensa 上非对齐的 32 位访问会进异常处理，慢且危险。*/
static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t) (v & 0xFF);
  p[1] = (uint8_t) ((v >> 8) & 0xFF);
  p[2] = (uint8_t) ((v >> 16) & 0xFF);
  p[3] = (uint8_t) ((v >> 24) & 0xFF);
}

ImeDict::~ImeDict() { this->unload(); }

void ImeDict::unload() {
  if (this->blob_) {
    heap_caps_free(this->blob_);
    this->blob_ = nullptr;
  }
  this->size_ = 0;
  this->word_count_ = 0;
  this->key_count_ = 0;
  this->bigram_count_ = 0;
}

bool ImeDict::load(const std::string &path, std::string &error, size_t psram_cap, bool want_bigram) {
  this->unload();

  FILE *f = fopen(path.c_str(), "rb");
  if (f == nullptr) {
    error = "无法打开";
    return false;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    error = "无法 seek";
    return false;
  }
  long sz = ftell(f);
  if (sz < HEADER_SIZE) {
    fclose(f);
    error = "文件太小";
    return false;
  }
  if ((size_t) sz > psram_cap) {
    fclose(f);
    char buf[64];
    snprintf(buf, sizeof(buf), "超过 PSRAM 上限 (%ld > %u)", sz, (unsigned) psram_cap);
    error = buf;
    return false;
  }
  rewind(f);

  /*先只读 64 字节头，拿到 BIGRAM 段的起点。BIGRAM 永远在文件末尾，
   *所以不装它的时候只要读前面那段就够了 —— PSRAM 紧张时能省下 100KB+，
   *而候选质量只掉几个点（详见 docs/ime-pinyin-improvement.md）。*/
  uint8_t hdr[HEADER_SIZE];
  if (fread(hdr, 1, HEADER_SIZE, f) != HEADER_SIZE) {
    fclose(f);
    error = "读头部失败";
    return false;
  }
  size_t keep = (size_t) sz;
  uint32_t bigram_off = rd32(hdr + 56);
  if (!want_bigram && bigram_off >= HEADER_SIZE && bigram_off < (uint32_t) sz) {
    keep = bigram_off;
  }

  uint8_t *blob = (uint8_t *) heap_caps_malloc(keep, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (blob == nullptr) {
    fclose(f);
    error = "PSRAM 分配失败";
    return false;
  }
  memcpy(blob, hdr, HEADER_SIZE);
  size_t got = HEADER_SIZE + fread(blob + HEADER_SIZE, 1, keep - HEADER_SIZE, f);
  if (got != keep) {
    fclose(f);
    heap_caps_free(blob);
    error = "读取不完整";
    return false;
  }

  if (keep < (size_t) sz) {
    /*截断后头部里的 bigram 偏移要清掉，否则校验会认为越界；
     *CRC 覆盖的是整个 body，所以剩下的尾巴还要流式读一遍算进去。
     *用 1KB 栈缓冲，不占堆。*/
    uint32_t zero = 0;
    memcpy(blob + 56, &zero, 4);
    uint32_t crc = crc32_begin();
    crc = crc32_update(crc, blob + HEADER_SIZE, keep - HEADER_SIZE);
    uint8_t chunk[1024];
    size_t rest = (size_t) sz - keep;
    while (rest > 0) {
      size_t want = rest < sizeof(chunk) ? rest : sizeof(chunk);
      if (fread(chunk, 1, want, f) != want) {
        fclose(f);
        heap_caps_free(blob);
        error = "读取尾巴失败";
        return false;
      }
      crc = crc32_update(crc, chunk, want);
      rest -= want;
    }
    fclose(f);
    if (crc32_end(crc) != rd32(blob + 60)) {
      heap_caps_free(blob);
      error = "CRC 校验失败";
      return false;
    }
  } else {
    fclose(f);
    /*完整装载也在这里先校验一次：截断分支已经校验过了，parse_header_ 里
     *不再重复算 CRC（否则截断的文件必然对不上）。*/
    if (crc32_std(blob + HEADER_SIZE, keep - HEADER_SIZE) != rd32(blob + 60)) {
      heap_caps_free(blob);
      error = "CRC 校验失败";
      return false;
    }
  }

  this->blob_ = blob;
  this->size_ = keep;
  if (!this->parse_header_(error)) {
    this->unload();
    return false;
  }

  ESP_LOGI(TAG, "loaded %s: %u words, %u keys, %u bigram, %u/%u bytes", path.c_str(),
           (unsigned) this->word_count_, (unsigned) this->key_count_, (unsigned) this->bigram_count_,
           (unsigned) this->size_, (unsigned) sz);
  return true;
}

bool ImeDict::parse_header_(std::string &error) {
  const uint8_t *b = this->blob_;
  if (rd32(b) != MAGIC) {
    error = "magic 不匹配";
    return false;
  }
  if (rd16(b + 4) != VERSION) {
    error = "version 不支持";
    return false;
  }
  if (rd16(b + 6) != HEADER_SIZE) {
    error = "header_size 不匹配";
    return false;
  }
  this->flags_ = rd32(b + 8);
  this->word_count_ = rd32(b + 12);
  this->key_count_ = rd32(b + 16);
  this->char_count_ = rd32(b + 20);
  this->block_size_ = rd32(b + 24);
  this->off_chars_ = rd32(b + 28);
  this->off_syl_ = rd32(b + 32);
  this->off_words_ = rd32(b + 36);
  this->off_weights_ = rd32(b + 40);
  this->off_keys_ = rd32(b + 44);
  this->off_blocks_ = rd32(b + 48);
  this->off_postings_ = rd32(b + 52);
  this->off_bigram_ = rd32(b + 56);
  uint32_t crc_stored = rd32(b + 60);

  if (this->word_count_ == 0 || this->word_count_ > 65535) {
    error = "word_count 越界";
    return false;
  }
  if (this->block_size_ == 0) {
    error = "block_size 为 0";
    return false;
  }

  /*Section 偏移必须单调递增且都在文件内；BIGRAM 可选。*/
  const uint32_t offs[] = {this->off_chars_, this->off_syl_,      this->off_words_,
                           this->off_weights_, this->off_keys_,  this->off_blocks_,
                           this->off_postings_};
  uint32_t prev = HEADER_SIZE;
  for (uint32_t off : offs) {
    if (off < prev || off >= this->size_) {
      error = "section 偏移越界";
      return false;
    }
    prev = off;
  }
  if (this->off_bigram_ != 0 && (this->off_bigram_ < prev || this->off_bigram_ >= this->size_)) {
    error = "bigram 偏移越界";
    return false;
  }

  /*CRC 已经在 load() 里算过（截断装载时也把尾巴流式算进去了），这里不再重复。
   *crc_stored 仅作为「这个文件带不带 CRC」的标记。*/
  if (crc_stored == 0) {
    error = "缺少 crc32";
    return false;
  }

  /*CHARS：u32 codepoint + u16 weight。*/
  if (this->off_chars_ + (uint64_t) this->char_count_ * 6 > this->off_syl_) {
    error = "CHARS 越界";
    return false;
  }

  /*SYL：u16 count，然后 {u8 len; char[8]}。*/
  if (this->off_syl_ + 2 > this->size_) {
    error = "SYL 越界";
    return false;
  }
  this->syl_count_ = rd16(b + this->off_syl_);
  if (this->off_syl_ + 2 + (uint64_t) this->syl_count_ * SYL_ENTRY_SIZE > this->off_words_) {
    error = "SYL 越界";
    return false;
  }
  this->max_syl_len_ = 0;
  for (uint16_t i = 0; i < this->syl_count_; i++) {
    uint8_t ln = b[this->off_syl_ + 2 + i * SYL_ENTRY_SIZE];
    if (ln == 0 || ln > 8) {
      error = "音节长度非法";
      return false;
    }
    if (ln > this->max_syl_len_) this->max_syl_len_ = ln;
  }

  /*WORDS：u16 page_size, u32 page_count, u32 page_off[]，然后页数据。*/
  if (this->off_words_ + 6 > this->off_weights_) {
    error = "WORDS 头越界";
    return false;
  }
  this->page_size_ = rd16(b + this->off_words_);
  this->page_count_ = rd32(b + this->off_words_ + 2);
  if (this->page_size_ == 0 || this->page_count_ == 0) {
    error = "WORDS 分页非法";
    return false;
  }
  if (this->off_words_ + 6 + (uint64_t) this->page_count_ * 4 > this->off_weights_) {
    error = "WORDS 页表越界";
    return false;
  }
  if ((uint64_t) this->page_count_ * this->page_size_ < this->word_count_) {
    error = "WORDS 页数不足";
    return false;
  }

  /*BLOCKS：u32 block_count，然后 {u32 key_start; u32 key_off; u8 len; u16 first[8]}。*/
  if (this->off_blocks_ + 4 > this->off_postings_) {
    error = "BLOCKS 越界";
    return false;
  }
  this->block_count_ = rd32(b + this->off_blocks_);
  if (this->off_blocks_ + 4 + (uint64_t) this->block_count_ * BLOCK_HDR_SIZE > this->off_postings_) {
    error = "BLOCKS 越界";
    return false;
  }

  /*POSTINGS：u32 count，然后 u16 ids[]。*/
  if (this->off_postings_ + 4 > this->size_) {
    error = "POSTINGS 越界";
    return false;
  }
  this->postings_count_ = rd32(b + this->off_postings_);
  uint32_t postings_end = this->off_bigram_ ? this->off_bigram_ : this->size_;
  if (this->off_postings_ + 4 + (uint64_t) this->postings_count_ * 2 > postings_end) {
    error = "POSTINGS 越界";
    return false;
  }

  /*BIGRAM（可选）：u32 count，然后 {u16 prev; u16 next; i8 bonus}。*/
  this->bigram_count_ = 0;
  if ((this->flags_ & 1) && this->off_bigram_) {
    this->bigram_count_ = rd32(b + this->off_bigram_);
    if (this->off_bigram_ + 4 + (uint64_t) this->bigram_count_ * 5 > this->size_) {
      error = "BIGRAM 越界";
      return false;
    }
  }

  this->normalize_offsets_();
  return true;
}

/**
 * 文件里的 WORDS 页偏移和 BLOCKS 的键偏移存的是相对整个文件的绝对偏移（生成器
 * 直接写的文件位置）。查询时统一按 section 相对偏移走更快也更不容易出错，所以
 * 装载时把它们就地改成相对值（blob 是我们自己的，可以改）。
 */
void ImeDict::normalize_offsets_() {
  uint8_t *b = this->blob_;
  for (uint32_t i = 0; i < this->page_count_; i++) {
    uint8_t *slot = b + this->off_words_ + 6 + i * 4;
    uint32_t abs = rd32(slot);
    if (abs < this->off_words_) abs = this->off_words_;
    wr32(slot, abs - this->off_words_);
  }
  for (uint32_t i = 0; i < this->block_count_; i++) {
    uint8_t *slot = b + this->off_blocks_ + 4 + i * BLOCK_HDR_SIZE + 4;
    uint32_t abs = rd32(slot);
    if (abs < this->off_keys_) abs = this->off_keys_;
    wr32(slot, abs - this->off_keys_);
  }
}


uint8_t ImeDict::word_char_count(uint32_t wid) const {
  if (wid >= this->word_count_) return 0;
  uint32_t page = wid / this->page_size_;
  uint32_t slot = wid % this->page_size_;
  const uint8_t *pages = this->blob_ + this->off_words_;
  uint32_t p = rd32(pages + 6 + page * 4);
  for (uint32_t i = 0; i < slot; i++) p += 1 + (uint32_t) pages[p] * 2;
  return pages[p];
}

size_t ImeDict::word_text(uint32_t wid, char *out, size_t cap) const {
  if (wid >= this->word_count_ || cap < 4) return 0;
  uint32_t page = wid / this->page_size_;
  uint32_t slot = wid % this->page_size_;
  const uint8_t *pages = this->blob_ + this->off_words_;
  uint32_t p = rd32(pages + 6 + page * 4);
  for (uint32_t i = 0; i < slot; i++) p += 1 + (uint32_t) pages[p] * 2;
  uint8_t n = pages[p];
  const uint8_t *chars = this->blob_ + this->off_chars_;
  size_t written = 0;
  for (uint8_t i = 0; i < n; i++) {
    uint16_t cid = rd16(pages + p + 1 + i * 2);
    if (cid >= this->char_count_) break;
    uint32_t cp = rd32(chars + cid * 6);
    /*UTF-8 编码 BMP 内的码点（3 字节）*/
    if (cp < 0x80) {
      if (written + 1 >= cap) break;
      out[written++] = (char) cp;
    } else if (cp < 0x800) {
      if (written + 2 >= cap) break;
      out[written++] = (char) (0xC0 | (cp >> 6));
      out[written++] = (char) (0x80 | (cp & 0x3F));
    } else {
      if (written + 3 >= cap) break;
      out[written++] = (char) (0xE0 | (cp >> 12));
      out[written++] = (char) (0x80 | ((cp >> 6) & 0x3F));
      out[written++] = (char) (0x80 | (cp & 0x3F));
    }
  }
  out[written] = '\0';
  return written;
}

int8_t ImeDict::word_weight(uint32_t wid) const {
  if (wid >= this->word_count_) return -127;
  return (int8_t) this->blob_[this->off_weights_ + wid];
}

int ImeDict::lookup(const uint16_t *key, uint8_t key_len, uint32_t *out, int max) const {
  if (key == nullptr || key_len == 0 || max <= 0 || this->block_count_ == 0) return 0;

  const uint8_t *b = this->blob_;
  const uint8_t *blocks = b + this->off_blocks_;
  const uint8_t *keys = b + this->off_keys_;

  /*二分：找最后一个 first_key <= key 的块。*/
  int32_t lo = 0, hi = (int32_t) this->block_count_ - 1, best = -1;
  while (lo <= hi) {
    int32_t mid = (lo + hi) / 2;
    const uint8_t *hdr = blocks + 4 + mid * BLOCK_HDR_SIZE;
    uint8_t flen = hdr[8];
    const uint8_t *first = hdr + 9;
    int cmp = 0;
    uint8_t n = (flen < key_len) ? flen : key_len;
    for (uint8_t i = 0; i < n; i++) {
      uint16_t a = rd16(first + i * 2), k = key[i];
      if (a != k) { cmp = (a < k) ? -1 : 1; break; }
    }
    if (cmp == 0) cmp = (flen < key_len) ? -1 : (flen > key_len) ? 1 : 0;
    if (cmp <= 0) { best = mid; lo = mid + 1; } else { hi = mid - 1; }
  }
  if (best < 0) return 0;

  const uint8_t *hdr = blocks + 4 + best * BLOCK_HDR_SIZE;
  uint32_t idx = rd32(hdr);
  uint32_t p = rd32(hdr + 4);
  uint32_t end = (idx + this->block_size_ < this->key_count_) ? idx + this->block_size_ : this->key_count_;

  /*顺序解码块内每条，和目标比较。键按字典序，所以一旦大于目标就可以停。*/
  uint16_t cur[MAX_KEY_SYL];
  uint8_t cur_len = 0;
  bool first = true;
  for (uint32_t i = idx; i < end; i++) {
    uint8_t packed = keys[p];
    uint8_t shared = packed >> 4, new_cnt = packed & 0xF;
    uint32_t pstart = rd16(keys + p + 1);
    p += 3;
    if (first) {
      /*块首键在 BLOCKS 里存了完整副本。前向编码的 shared 是相对上一块末键的，
       *跨块后没有意义，所以首条直接用块头里的 first_key，再把 p 跳过它的新增音节。*/
      uint8_t flen = hdr[8];
      cur_len = 0;
      for (uint8_t k = 0; k < flen && k < MAX_KEY_SYL; k++) cur[cur_len++] = rd16(hdr + 9 + k * 2);
      p += (uint32_t) new_cnt * 2;
      first = false;
    } else {
      if (shared > cur_len) return 0;  // 损坏
      cur_len = shared;
      for (uint8_t k = 0; k < new_cnt; k++) {
        if (cur_len >= MAX_KEY_SYL) return 0;
        cur[cur_len++] = rd16(keys + p + k * 2);
      }
      p += (uint32_t) new_cnt * 2;
    }

    int cmp = 0;
    uint8_t n = (cur_len < key_len) ? cur_len : key_len;
    for (uint8_t k = 0; k < n; k++) {
      if (cur[k] != key[k]) { cmp = (cur[k] < key[k]) ? -1 : 1; break; }
    }
    if (cmp == 0) cmp = (cur_len < key_len) ? -1 : (cur_len > key_len) ? 1 : 0;
    if (cmp == 0) {
      /*命中的词数 = 下一条的 post_start - 本条的。最后一条用 postings_count。*/
      uint32_t pstop;
      if (i + 1 < this->key_count_) {
        if (i + 1 < end) {
          pstop = rd16(keys + p + 1);
        } else {
          /*下一条在下一块，从它的块头读 post_start。*/
          const uint8_t *nhdr = blocks + 4 + (best + 1) * BLOCK_HDR_SIZE;
          uint32_t noff = rd32(nhdr + 4);
          pstop = rd16(keys + noff + 1);
        }
      } else {
        pstop = this->postings_count_;
      }
      uint32_t cnt = pstop > pstart ? pstop - pstart : 0;
      int n_out = 0;
      const uint8_t *post = b + this->off_postings_ + 4;
      for (uint32_t k = 0; k < cnt && n_out < max; k++) {
        out[n_out++] = rd16(post + (pstart + k) * 2);
      }
      return n_out;
    }
    if (cmp > 0) break;
  }
  return 0;
}

int8_t ImeDict::posting_weight(uint32_t k) const {
  if (k >= this->postings_count_) return -127;
  uint32_t wid = rd16(this->blob_ + this->off_postings_ + 4 + k * 2);
  if (wid >= this->word_count_) return -127;
  return (int8_t) this->blob_[this->off_weights_ + wid];
}

int8_t ImeDict::bigram(uint32_t prev, uint32_t next) const {
  if (this->bigram_count_ == 0) return 0;
  const uint8_t *b = this->blob_ + this->off_bigram_ + 4;
  /*按 (prev, next) 升序，先二分 prev 的区间，再顺序扫 next。*/
  int32_t lo = 0, hi = (int32_t) this->bigram_count_ - 1;
  int32_t start = -1;
  while (lo <= hi) {
    int32_t mid = (lo + hi) / 2;
    uint16_t a = rd16(b + mid * 5);
    if (a >= prev) { start = (a == prev) ? mid : start; hi = mid - 1; }
    else lo = mid + 1;
  }
  /*上面只找到某个 prev 的位置，再往前找到第一个。*/
  if (start < 0) return 0;
  while (start > 0 && rd16(b + (start - 1) * 5) == prev) start--;
  for (int32_t i = start; i < (int32_t) this->bigram_count_; i++) {
    uint16_t a = rd16(b + i * 5), nb = rd16(b + i * 5 + 2);
    if (a != prev) break;
    if (nb == next) return (int8_t) b[i * 5 + 4];
  }
  return 0;
}

const char *ImeDict::syllable(uint16_t i, uint8_t *len) const {
  if (i >= this->syl_count_) {
    *len = 0;
    return "";
  }
  const uint8_t *e = this->blob_ + this->off_syl_ + 2 + i * SYL_ENTRY_SIZE;
  *len = e[0];
  return (const char *) (e + 1);
}

void ImeDict::for_each_key(KeyVisitor cb, void *user) const {
  if (cb == nullptr || this->block_count_ == 0) return;
  const uint8_t *b = this->blob_;
  const uint8_t *blocks = b + this->off_blocks_;
  const uint8_t *keys = b + this->off_keys_;

  uint16_t cur[MAX_KEY_SYL];
  for (uint32_t blk = 0; blk < this->block_count_; blk++) {
    const uint8_t *hdr = blocks + 4 + blk * BLOCK_HDR_SIZE;
    uint32_t idx = rd32(hdr);
    uint32_t p = rd32(hdr + 4);  // 已归一化为相对 KEYS 的偏移
    uint8_t flen = hdr[8];
    if (flen > MAX_KEY_SYL) return;
    for (uint8_t k = 0; k < flen; k++) cur[k] = rd16(hdr + 9 + k * 2);
    uint8_t cur_len = flen;

    uint32_t end = (idx + this->block_size_ < this->key_count_) ? idx + this->block_size_ : this->key_count_;
    for (uint32_t i = idx; i < end; i++) {
      uint8_t packed = keys[p];
      uint8_t shared = packed >> 4, new_cnt = packed & 0xF;
      uint32_t pstart = rd16(keys + p + 1);
      p += 3;
      if (i != idx) {  // 块首条已在 hdr 里
        if (shared > cur_len) return;
        cur_len = shared;
        for (uint8_t k = 0; k < new_cnt; k++) {
          if (cur_len >= MAX_KEY_SYL) return;
          cur[cur_len++] = rd16(keys + p + k * 2);
        }
      }
      p += (uint32_t) new_cnt * 2;

      /*该键的词数 = 下一条的 post_start - 本条的（最后一条用总数）。*/
      uint32_t pstop;
      if (i + 1 < this->key_count_) {
        if (i + 1 < end) {
          pstop = rd16(keys + p + 1);
        } else {
          const uint8_t *nhdr = blocks + 4 + (blk + 1) * BLOCK_HDR_SIZE;
          uint32_t noff = rd32(nhdr + 4);
          pstop = rd16(keys + noff + 1);
        }
      } else {
        pstop = this->postings_count_;
      }
      uint32_t pcnt = pstop > pstart ? pstop - pstart : 0;
      cb(cur, cur_len, pstart, pcnt, user);
    }
  }
}

}  // namespace pinyin_ime
}  // namespace esphome

