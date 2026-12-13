#include "include/Receiver.hpp"
#include "include/SequenceFilter.hpp"
#include "include/constants.hpp"
#include "include/serialise.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netdb.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <utility>

class Receiver::Impl {
public:
  Impl(const char *listenPort, AudioBridge bridge)
      : audioBridge(std::move(bridge)),
        listenPort(listenPort ? listenPort : "") {}

  ~Impl() { stop(); }

  NetworkStatus open() {
    if (sockfd >= 0) {
      return NetworkStatus::ok;
    }

    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo *servinfo = nullptr;
    int rv = getaddrinfo(nullptr, listenPort.c_str(), &hints, &servinfo);
    if (rv != 0) {
      fprintf(stderr, "listener: getaddrinfo: %s\n", gai_strerror(rv));
      return NetworkStatus::listenUnavailable;
    }

    struct addrinfo *p = nullptr;
    for (p = servinfo; p != nullptr; p = p->ai_next) {
      sockfd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
      if (sockfd == -1) {
        perror("listener: socket");
        continue;
      }
      if (bind(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
        perror("listener: bind");
        close(sockfd);
        sockfd = -1;
        continue;
      }
      break;
    }

    freeaddrinfo(servinfo);

    if (p == nullptr) {
      return NetworkStatus::listenUnavailable;
    }

    struct timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return NetworkStatus::ok;
  }

  void receive() {
    // One byte bigger than a valid packet. UDP cuts a packet to fit the buffer,
    // so with an exact-size buffer, a packet that is too long looks valid.
    array<int8_t, sizeof(AudioPacket) + 1> buf{};

    while (running.load(std::memory_order_acquire)) {
      ssize_t numbytes =
          recvfrom(sockfd, buf.data(), buf.size(), 0, nullptr, nullptr);
      if (numbytes < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          continue;
        }
        if (!running.load(std::memory_order_acquire)) {
          break;
        }
        perror("recvfrom");
        break;
      }
      if (numbytes != static_cast<ssize_t>(sizeof(AudioPacket))) {
        continue;
      }

      PacketBuffer packet;
      std::memcpy(packet.data(), buf.data(), packet.size());
      AudioPacket audio = deSerialisePacket(packet);
      if (!sequenceFilter.accept(audio.session_id, audio.sequence_number)) {
        continue;
      }
      audioBridge.pushPlayback(audio.payload.data(), kSamplesPerFrame);
    }
  }

  NetworkStatus start() {
    if (running.load(std::memory_order_acquire)) {
      return NetworkStatus::ok;
    }
    NetworkStatus status = open();
    if (status != NetworkStatus::ok) {
      return status;
    }
    sequenceFilter.reset();
    running.store(true, std::memory_order_release);
    worker = std::thread(&Impl::receive, this);
    return NetworkStatus::ok;
  }

  void stop() {
    running.store(false, std::memory_order_release);
    if (sockfd >= 0) {
      shutdown(sockfd, SHUT_RDWR);
    }
    if (worker.joinable()) {
      worker.join();
    }
    if (sockfd >= 0) {
      close(sockfd);
      sockfd = -1;
    }
  }

  AudioBridge audioBridge;
  std::string listenPort;
  SequenceFilter sequenceFilter; // only used by the worker while it is running
  std::thread worker;
  std::atomic<bool> running{false};
  int sockfd = -1;
};

Receiver::Receiver(const char *listenPort, AudioBridge audioBridge) {
  impl = std::make_shared<Impl>(listenPort, std::move(audioBridge));
}

Receiver::~Receiver() = default;
NetworkStatus Receiver::open() { return impl->open(); }
NetworkStatus Receiver::start() { return impl->start(); }
void Receiver::stop() { impl->stop(); }
