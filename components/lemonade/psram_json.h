#pragma once

// ArduinoJson 的 PSRAM 分配器。
//
// 解析/序列化聊天记录、联系人、桌面布局这类"文档"时，ArduinoJson 会做很多次小分配。
// 走内部堆的话每次都是几百个小块，反复申请释放很容易把内部 RAM 打碎（表现就是
// "用一会儿可用内存少了一截，而且回不来"）。这里统一丢到 PSRAM 上，内部堆只留
// 真正需要的部分。

#include <ArduinoJson.h>

#include <esp_heap_caps.h>

namespace lemonade {

struct PsramJsonAllocator : ArduinoJson::Allocator {
  void *allocate(size_t size) override {
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (p == nullptr) p = malloc(size);
    return p;
  }
  void deallocate(void *pointer) override { heap_caps_free(pointer); }
  void *reallocate(void *pointer, size_t new_size) override {
    void *p = heap_caps_realloc(pointer, new_size, MALLOC_CAP_SPIRAM);
    if (p == nullptr) p = realloc(pointer, new_size);
    return p;
  }
};

// 用一个共享实例就够了：分配器本身没有状态。
inline PsramJsonAllocator &psram_json_allocator() {
  static PsramJsonAllocator instance;
  return instance;
}

}  // namespace lemonade
