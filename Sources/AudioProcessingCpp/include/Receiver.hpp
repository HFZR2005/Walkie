#pragma once
#include "AudioProcessing.hpp"
#include "NetworkStatus.hpp"
#include <memory>

// Call open(), start() and stop() from one controlling thread.
class Receiver {
public:
  // Keeps its own copy of the bridge, which shares the same queues.
  Receiver(const char *listenPort, AudioBridge audioBridge);
  ~Receiver();
  Receiver(const Receiver &) = delete;
  Receiver &operator=(const Receiver &) = delete;

  NetworkStatus open();  // binds the port; does nothing if already open
  NetworkStatus start(); // opens if needed, so it also works after stop()
  void stop();

private:
  class Impl;
  std::shared_ptr<Impl> impl;
};
