#pragma once
#include <cstdint>

namespace proto {
constexpr uint32_t kMagic = 0x31434E4Cu; // bytes "LNC1"
constexpr uint16_t kVersion = 2; // v2: AES-256-GCM records + 8-byte record header
constexpr uint16_t kDefaultPort = 47890;
constexpr uint32_t kPbkdf2Iterations = 120000;
constexpr uint32_t kMaxRecord = 64u * 1024u * 1024u;
constexpr int kTileSize = 64;
constexpr uint32_t kFileChunk = 64u * 1024u;
constexpr uint32_t kMaxClipboard = 4u * 1024u * 1024u;

// Plaintext handshake sizes (bytes).
constexpr int kCHelloSize = 40;  // magic(4) version(2) flags(2) clientNonce(32)
constexpr int kSHeaderSize = 40;  // magic(4) version(2) status(2) serverNonce(32)
// CHello flags; older servers ignore them.
constexpr uint16_t CH_BUSY_NAME = 1; // understands MSG_BUSY: a busy server goes on to check the password instead of answering HS_BUSY
constexpr int kProofSize = 32;
constexpr int kAuthReplySize = 33; // ok(1) serverProof(32)

enum HandshakeStatus : uint16_t {
    HS_OK = 0,
    HS_BAD_VERSION = 1,
    HS_BUSY = 2,
    HS_LOCKED = 3,
    HS_UNAVAILABLE = 4,
};

// Message types carried inside the encrypted channel.
enum MsgType : uint16_t {
    MSG_CLIENT_HELLO = 1,   // C->S : name string, version
    MSG_SESSION_INFO = 2,   // S->C : hostName, targets, currentTarget, fps, flags (sent again when the host monitors change)
    MSG_REQUEST_TARGET = 3, // C->S : u16 targetIndex
    MSG_VIDEO_FRAME = 4,    // S->C
    MSG_MOUSE = 5,          // C->S
    MSG_KEY = 6,            // C->S
    MSG_CLIPBOARD = 7,      // both : text blob (UTF-8)
    MSG_FILE_OFFER = 8,     // both
    MSG_FILE_ACCEPT = 9,    // both
    MSG_FILE_CHUNK = 10,    // both
    MSG_FILE_END = 11,      // both
    MSG_PING = 12,
    MSG_PONG = 13,
    MSG_SAS = 14,           // C->S : Ctrl+Alt+Del
    MSG_DISCONNECT = 15,    // both
    MSG_NOTIFY = 16,        // S->C : toast text
    MSG_VIDEO_H264 = 17,    // S->C : u32 frameId, u32 w, u32 h, u32 codedW, u32 codedH, u16 target, u8 flags, u8 0, Annex-B access unit
    MSG_FRAME_ACK = 18,     // C->S : u32 frameId (sent on receipt; drives congestion control)
    MSG_REQUEST_KEYFRAME = 19, // C->S : decoder (re)started and needs an IDR frame
    MSG_CURSOR = 20,        // S->C : u8 CursorKind, then u16 system cursor id, or u16 w, h, hotX, hotY + w*h BGRA
    MSG_EXACT_TILES = 22,   // S->C : u32 frameId, u32 w, u32 h, u16 target, u16 tileCount, tiles as in MSG_VIDEO_FRAME; lossless, drawn over
                            // the current picture and acknowledged with MSG_FRAME_ACK (ids shared with MSG_VIDEO_H264)
    MSG_REQUEST_FPS = 23,   // C->S : u16 fps, for this session only; answered with MSG_SESSION_INFO. Only after SF_SET_FPS
    MSG_BUSY = 24,          // S->C : name of the computer in session (may be empty), in place of MSG_SESSION_INFO. Only after CH_BUSY_NAME
    // 25 to 29 are free.
    MSG_UDP_OPEN = 30,      // C->S : u16 client UDP port, 0 = picture over TCP only. Only after SF_UDP
    MSG_UDP_READY = 31,     // S->C : u16 server UDP port, 0 = could not open one
    MSG_UDP_STATE = 32,     // S->C : u8 1 = picture goes over UDP now (udp.h), 0 = over TCP
    MSG_FILE_ACK = 21,      // both : u32 id (one per MSG_FILE_CHUNK, after it was written to disk)
};

// Capabilities appended by the client to MSG_CLIENT_HELLO (u32 after the version). Older servers ignore them.
enum ClientCaps : uint32_t {
    CAP_H264 = 1,
    CAP_CURSOR = 2, // understands MSG_CURSOR
    CAP_FILE_ACK = 4, // acknowledges MSG_FILE_CHUNK
    CAP_EXACT = 8, // understands MSG_EXACT_TILES and H264_KEEP
    CAP_TILE_XOR = 16, // understands TILE_XOR_LZ4 in MSG_EXACT_TILES
};

enum CursorKind : uint8_t {
    CURSOR_DEFAULT = 0, // arrow (also used when the host hides its pointer)
    CURSOR_SYSTEM = 1,  // standard IDC_* cursor, drawn with the client's own cursor scheme
    CURSOR_CUSTOM = 2,  // application bitmap
};
constexpr int kMaxCursorSize = 256;

// Flags of MSG_VIDEO_H264.
enum H264FrameFlags : uint8_t {
    H264_KEY = 1,
    H264_KEEP = 2, // a bitmap (1 bit per kTileSize tile, row by row) precedes the access unit: set tiles are already exact, keep them
};

enum MouseAction : uint8_t {
    MOUSE_MOVE = 0,
    MOUSE_DOWN = 1,
    MOUSE_UP = 2,
    MOUSE_WHEEL = 3,
    MOUSE_HWHEEL = 4,
};

enum MouseButton : uint8_t {
    BTN_LEFT = 0,
    BTN_RIGHT = 1,
    BTN_MIDDLE = 2,
    BTN_X1 = 3,
    BTN_X2 = 4,
};

enum KeyFlags : uint32_t {
    KEY_DOWN = 1,
    KEY_EXTENDED = 2,
};

enum TileCodec : uint8_t {
    TILE_RAW = 0,
    TILE_LZ4 = 1,
    TILE_XOR_LZ4 = 2, // LZ4 of the tile XOR the exact pixels the client already shows there
};

enum FrameFlags : uint8_t {
    FF_FULL = 1,
};

// Feature flags in SESSION_INFO.
enum SessionFlags : uint32_t {
    SF_CLIPBOARD = 1,
    SF_FILES = 2,
    SF_H264 = 4,
    SF_FILE_ACK = 8, // the server acknowledges MSG_FILE_CHUNK
    SF_SET_FPS = 16, // the server understands MSG_REQUEST_FPS
    SF_UDP = 64, // the server understands MSG_UDP_OPEN; ids of MSG_VIDEO_H264 and MSG_EXACT_TILES start at 0 and have no gaps
};

} // namespace proto
