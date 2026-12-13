#pragma once
#include "Endpoint.hpp"
#include "NetworkStatus.hpp"
#include "serialise.h"
#include <cstdint>
#include <sys/socket.h>

class Sender {
public:
  explicit Sender(const Endpoint &remote);
  ~Sender();
  Sender(const Sender &) = delete;
  Sender &operator=(const Sender &) = delete;

  NetworkStatus open(); // does nothing if already open
  void send(const AudioPacket &packet);

private:
  Endpoint remote;
  int sockfd = -1;
  uint32_t session_id;
  uint32_t sequence_number = 0;
  struct sockaddr_storage address {};
  socklen_t address_len = 0;
};
