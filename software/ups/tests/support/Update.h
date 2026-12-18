#pragma once
class UpdateClass {
 public:
  bool running = false;
  bool isRunning() const { return running; }
};
extern UpdateClass Update;
