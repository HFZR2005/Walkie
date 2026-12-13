#ifndef SERIALISE_H
#define SERIALISE_H

#include <array>
#include <cstdint>
using std::array;

struct __attribute__((packed)) AudioPacket {
  uint32_t session_id;      // random per Sender, so a restart is recognisable
  uint32_t sequence_number; // counts up from 0 within a session
  array<int16_t, 160> payload;
};

using PacketBuffer = array<int8_t, sizeof(AudioPacket)>;

PacketBuffer serialisePacket(const AudioPacket &packet);
AudioPacket deSerialisePacket(const PacketBuffer &buffer);

#endif
