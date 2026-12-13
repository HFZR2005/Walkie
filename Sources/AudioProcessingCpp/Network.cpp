#include "include/Network.hpp"
#include "include/Receiver.hpp"
#include "include/Sender.hpp"
#include "include/constants.hpp"
#include "include/serialise.h"
#include <memory>
#include <utility>

class Network::Impl {
public:
  Impl(AudioBridge bridge, const char *listenPort, const Endpoint &remote)
      : audioBridge(std::move(bridge)), sender(remote),
        receiver(listenPort, audioBridge) {}

  NetworkStatus open() {
    NetworkStatus status = sender.open();
    if (status != NetworkStatus::ok) {
      return status;
    }
    return receiver.open();
  }

  NetworkStatus start() {
    NetworkStatus status = open();
    if (status != NetworkStatus::ok) {
      return status;
    }
    return receiver.start();
  }

  void send() {
    AudioPacket audioPacket{};
    while (audioBridge.queuedOutput() >= kSamplesPerFrame) {
      for (int i = 0; i < kSamplesPerFrame; i++) {
        audioBridge.popOutput(audioPacket.payload[static_cast<size_t>(i)]);
      }
      sender.send(audioPacket);
    }
  }

  void stop() { receiver.stop(); }

  AudioBridge audioBridge;
  Sender sender;
  Receiver receiver;
};

Network::Network(AudioBridge audioBridge, const char *listenPort,
                 const Endpoint &remote)
    : impl(std::make_shared<Impl>(std::move(audioBridge), listenPort, remote)) {
}

Network::~Network() = default;

NetworkStatus Network::open() { return impl->open(); }
NetworkStatus Network::start() { return impl->start(); }
void Network::send() { impl->send(); }
void Network::stop() { impl->stop(); }
