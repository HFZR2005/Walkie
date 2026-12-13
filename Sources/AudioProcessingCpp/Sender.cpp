#include "include/Sender.hpp"
#include <cstdio>
#include <cstring>
#include <netdb.h>
#include <random>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

Sender::Sender(const Endpoint &remote)
    : remote(remote), session_id(std::random_device{}()) {}

NetworkStatus Sender::open() {
  if (sockfd >= 0) {
    return NetworkStatus::ok;
  }

  struct addrinfo hints {};
  hints.ai_family = AF_INET; // IPv4 LAN addresses; discovery can still return a host:port
  hints.ai_socktype = SOCK_DGRAM;

  struct addrinfo *servinfo = nullptr;
  int rv = getaddrinfo(remote.host(), remote.port(), &hints, &servinfo);
  if (rv != 0) {
    fprintf(stderr, "talker: getaddrinfo: %s\n", gai_strerror(rv));
    return NetworkStatus::remoteUnavailable;
  }

  for (struct addrinfo *p = servinfo; p != nullptr; p = p->ai_next) {
    sockfd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (sockfd == -1) {
      perror("talker: socket");
      continue;
    }
    std::memcpy(&address, p->ai_addr, p->ai_addrlen);
    address_len = p->ai_addrlen;
    break;
  }
  freeaddrinfo(servinfo);

  return sockfd >= 0 ? NetworkStatus::ok : NetworkStatus::remoteUnavailable;
}

Sender::~Sender() {
  if (sockfd >= 0) {
    close(sockfd);
  }
}

void Sender::send(const AudioPacket &packet) {
  if (sockfd < 0) {
    return;
  }

  AudioPacket outgoing = packet;
  outgoing.session_id = session_id;
  outgoing.sequence_number = sequence_number;
  PacketBuffer buffer = serialisePacket(outgoing);

  if (sendto(sockfd, buffer.data(), buffer.size(), 0,
             reinterpret_cast<const struct sockaddr *>(&address),
             address_len) == -1) {
    perror("talker: sendto");
    return;
  }
  sequence_number++;
}
