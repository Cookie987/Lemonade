#pragma once

// LemonadeOS 的存储层。
//
// 目的：把"数据写到哪"从业务代码里剥出来。所有持久化数据（聊天记录、联系人、
// 桌面布局……）都通过这里拿路径，因此"写内部 flash 还是写 SD 卡"是运行时可切换
// 的一个开关，业务侧不需要知道。
//
// 为什么默认优先 SD：littlefs 在 flash 上，S3 写/擦 flash 期间会关 cache，而 PSRAM
// 也走同一个 cache，所以一次普通写会把碰 PSRAM 的任务（LVGL 的 draw buffer 就在
// 里面）一起冻住。SD 走 SDMMC + DMA，没有这个问题。
//
// 介质判定是"偏好 + 可用性"两段：偏好由用户在设置页选择（prefer_sd），可用性由
// YAML 侧把 sd_mmc_card 的状态推进来（set_sd_available）。本组件不直接依赖
// sd_mmc_card，避免循环依赖。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lemonade {

class Storage {
 public:
  // 由 LemonadeOS 组件的 setup() 调用；也可以重复调用（幂等）。
  void configure(bool prefer_sd, const std::string &sd_root, const std::string &internal_root);

  // YAML 侧探测到 SD 卡状态变化时推送（开机、插拔卡、进出读卡器模式）。
  void set_sd_available(bool available);
  bool sd_available() const { return this->sd_available_; }
  void set_prefer_sd(bool prefer);
  bool prefer_sd() const { return this->prefer_sd_; }

  // 当前实际落点是否 SD 卡；prefer_sd 但没卡时返回 false（自动回落到内部存储）。
  bool on_sd() const;

  // 活动根目录，例如 "/sdcard/var" 或 "/data"。
  const std::string &root() const;
  const std::string &sd_root() const { return this->sd_root_; }
  const std::string &internal_root() const { return this->internal_root_; }

  // 把相对路径解析成绝对路径，例如 "chat/pub.jsonl" -> "/data/chat/pub.jsonl"。
  std::string path(const std::string &rel) const;
  std::string path_on(bool sd, const std::string &rel) const;

  // 目录操作。ensure_dir 会逐级创建（mkdir -p）。
  bool ensure_dir(const std::string &rel);
  static bool ensure_dir_abs(const std::string &abs);
  static bool exists(const std::string &abs);

  // 原子写：先写 <file>.tmp 再换过去。FATFS 不支持覆盖式 rename，这里会先删目标
  // 再换、实在不行就直写兜底，所以两种文件系统上都能用。
  bool write_atomic(const std::string &rel, const char *data, size_t len);
  // 把 tmp 换到 dest（同上，供日志压缩复用）
  bool replace_abs(const std::string &tmp, const std::string &dest);
  bool read_all(const std::string &rel, std::string *out) const;
  bool remove(const std::string &rel);
  bool remove_abs(const std::string &abs);
  bool rename_abs(const std::string &from, const std::string &to);

  // 追加写入（JSONL 用），不读不重写旧内容。
  bool append_line(const std::string &rel, const char *data, size_t len);

  // 列目录，返回文件名（不含路径）。按前缀/后缀过滤，空串表示不过滤。
  std::vector<std::string> list(const std::string &rel, const std::string &prefix,
                               const std::string &suffix) const;
  std::vector<std::string> list_abs(const std::string &abs, const std::string &prefix,
                                    const std::string &suffix) const;

  // 把一个相对路径从"另一个根"搬过来（切介质、旧数据迁移用）。
  // 目标已存在时返回 true 且不覆盖。
  bool copy_from_other_root(const std::string &rel);
  bool copy_abs(const std::string &from_abs, const std::string &to_abs);

 private:
  bool prefer_sd_{false};
  bool sd_available_{false};
  std::string sd_root_{"/sdcard/var"};
  std::string internal_root_{"/data"};
};

// 全局单例：组件被禁用或未 setup 时也能安全使用（默认内部存储）。
Storage &storage();

}  // namespace lemonade
