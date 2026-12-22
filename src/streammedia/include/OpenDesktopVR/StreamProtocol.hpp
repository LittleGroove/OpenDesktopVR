// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Robert McGough
//
// Streams (ADR-053, doc 16): the messages on a session, after the
// handshake. Each is a type byte, a fixed little-endian header for media
// and input, and its bytes. Control messages are small JSON objects.
//
// Every timestamp is in 100 ns units on the sending computer's clock (QPC),
// counted from the stream's start:
//   video: when the sending computer's compositor showed the frame
//          (Windows.Graphics.Capture's SystemRelativeTime);
//   audio: the loopback capture time of the first sample.
// The browser keeps those two in step itself, so they go as they are, with
// no correction (SM-1; round 2: a self-measured correction made sync 35 ms
// worse, round 3: 7 ms without it).
#pragma once

#include <cstdint>

namespace OpenDesktopVR::Streams {

inline constexpr uint32_t SampleRate = 48000;
inline constexpr uint16_t Channels = 2;

enum MessageType : uint8_t {
  MessageVideo = 1,     // sending -> receiving: VideoHeader, then one H.264 access unit
  MessageAudio = 2,     // sending -> receiving: AudioHeader, then 16-bit stereo PCM
  MessageInput = 3,     // receiving -> sending: InputEvent
  MessageKeyRequest = 4,// receiving -> sending: the decoder needs a keyframe
  MessageControl = 5,   // either way: a JSON object with a "type"
  MessagePing = 6,      // either way, every 2 s: a silent link is a dead one
  MessageBye = 7,       // either way: closing, nothing more follows
};

#pragma pack(push, 1)
struct VideoHeader {
  int64_t mPts;
  uint32_t mSequence;
  uint8_t mKeyframe;
  uint8_t mReserved;
  uint16_t mWidth;// the encoded picture
  uint16_t mHeight;
  // Where the window's inside sits in the picture (it's fitted, keeping its
  // shape: black bars around it otherwise)
  uint16_t mContentLeft;
  uint16_t mContentTop;
  uint16_t mContentWidth;
  uint16_t mContentHeight;
};
static_assert(sizeof(VideoHeader) == 26);

struct AudioHeader {
  int64_t mPts;
  uint64_t mFirstSample;// a continuous count of samples: a gap in the sound advances it
  uint32_t mFrames;
};
static_assert(sizeof(AudioHeader) == 20);

enum InputKind : uint8_t {
  InputMove = 1,
  InputButtonDown = 2,
  InputButtonUp = 3,
  InputWheel = 4,// vertical: positive turns away from the user
  InputHWheel = 5,
  InputKeyDown = 6,
  InputKeyUp = 7,
  InputReleaseAll = 8,// the receiving side let go (the panel hid, a tracking gap): release everything held
  InputText = 9,      // a character no key of the layout types: mScan is its UTF-16 unit
};

// Modifiers held with a key or button. They aren't keys of their own:
// Open Desktop VR's keyboard holds them in the key state (doc 07).
inline constexpr uint8_t ModShift = 1;
inline constexpr uint8_t ModControl = 2;
inline constexpr uint8_t ModAlt = 4;

struct InputEvent {
  uint8_t mKind;  // InputKind
  uint8_t mMods;  // Mod* bits
  uint8_t mButton;// buttons: 1 left, 2 right, 3 middle, 4 back, 5 forward
  uint8_t mVk;    // keys: the virtual key
  uint16_t mScan; // keys: the scan code, 0xE0xx for an extended key
  int16_t mWheel; // wheels: the turn, 120 a notch
  float mX;       // the point in the window's inside, 0 to 1 across
  float mY;       // and down
};
static_assert(sizeof(InputEvent) == 16);
#pragma pack(pop)

}// namespace OpenDesktopVR::Streams
