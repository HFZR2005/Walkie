#pragma once
#include "AudioProcessing.hpp"
#include "Endpoint.hpp"
#include "NetworkStatus.hpp"
#include <memory>

class Network {
public:
  // listenPort is local. remote is whoever we send to — CLI today, discovery later.
  // Keeps its own copy of the bridge, which shares the same queues. A reference
  // would not be safe: Swift only guarantees the address during the call.
  Network(AudioBridge audioBridge, const char *listenPort,
          const Endpoint &remote);
  ~Network();

  // Looks up the remote and binds the port, so setup errors show up before any
  // audio starts. start() also does this if it hasn't been done.
  NetworkStatus open();
  NetworkStatus start();
  void send(); // caller drives timing; no send thread
  void stop();

private:
  class Impl;
  std::shared_ptr<Impl> impl;
};
