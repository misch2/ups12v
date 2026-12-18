#pragma once
#include <cstddef>
#include <cstdint>
constexpr int U_FLASH = 0;
class UpdateClass {
 public:
  bool running = false, selected = false, failBegin = false, failWrite = false, failEnd = false;
  int writes = 0, aborts = 0;
  uint8_t error = 0;
  uint8_t getError() const { return error; }
  bool isRunning() const { return running; }
  void onProgress(std::nullptr_t) {}
  bool begin(size_t size, int command) {
    if (command != U_FLASH || size < 24 || failBegin) return false;
    running = true;
    return true;
  }
  size_t write(uint8_t*, size_t count) {
    ++writes;
    if (failWrite) {
      error = 1;
      return 0;
    }
    return count;
  }
  bool end(bool partial) {
    if (partial || failEnd) {
      error = 9;
      return false;
    }
    selected = true;
    running = false;
    return true;
  }
  void abort() {
    ++aborts;
    error = 12;
    running = false;
  }
};
extern UpdateClass Update;
