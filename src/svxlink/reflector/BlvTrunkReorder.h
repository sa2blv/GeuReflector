/**
@file    BlvTrunkReorder.h
@brief   Receive-side reorder buffer for BLV (UDP) trunk audio
@date    2026-11-30

BLV trunk audio (MsgUdpAudio_trunk, type 101) is plain UDP. Before this
change every frame was sent with sequence number 0 and relayed the instant
it arrived, so a frame that overtook another on the network was played out
of order by the nodes (the reflector gives every client its own, gap-free
sequence numbers, so a node cannot see the reordering), and a lost frame
was invisible.

Senders now put a running sequence number (1..65535, 0 is never used) per
peer and talk group in the ReflectorUdpMsgV2 header. This class keeps one
stream per (source host, local TG) and hands frames on strictly in order:

  - in-order frames are delivered at once (no added delay),
  - a frame that arrives ahead of a gap is held until the missing frame
    turns up, or at most max_wait_ms; then the gap is skipped (lost),
  - frames older than the last delivered one (late) and duplicates are
    dropped,
  - a big jump either way (sender restart) resynchronises the stream. The
    sender's numbers run on across transmissions, so after a pause the
    stream simply continues; only a backwards step after a pause longer
    than the idle timeout is taken as a sender restart,
  - a new or resynchronised stream does not trust its first frame to be
    the earliest: it waits up to max_wait_ms for the frame before it, so a
    swap of the very first two frames is put right too.

Frames with sequence number 0 come from a sender without this support and
must be passed on directly by the caller (old behaviour).
*/

#ifndef BLV_TRUNK_REORDER_INCLUDED
#define BLV_TRUNK_REORDER_INCLUDED

#include <sigc++/sigc++.h>
#include <json/json.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

#include <AsyncTimer.h>

#include "ReflectorMsg.h"


class BlvTrunkReorder : public sigc::trackable
{
  public:
    using Deliver =
        std::function<void(const std::string& src, MsgUdpAudio_trunk& msg)>;

    struct Stats
    {
      uint64_t delivered = 0;   // frames handed on
      uint64_t held      = 0;   // frames that had to wait for a gap
      uint64_t lost      = 0;   // missing frames skipped after max wait
      uint64_t late      = 0;   // dropped: older than what was delivered
      uint64_t dup       = 0;   // dropped: duplicate
      uint64_t resync    = 0;   // sequence jumps / sender restarts
    };

    // Sequence numbers live in 1..65535; 0 means "no sequence number".
    static uint16_t nextSeq(uint16_t seq)
    {
      return (seq >= 65535) ? 1 : static_cast<uint16_t>(seq + 1);
    }

    static uint16_t prevSeq(uint16_t seq)
    {
      return (seq <= 1) ? 65535 : static_cast<uint16_t>(seq - 1);
    }

    // Signed distance from b to a on the 1..65535 ring.
    static int seqDiff(uint16_t a, uint16_t b);

    explicit BlvTrunkReorder(Deliver deliver);
    ~BlvTrunkReorder(void);

    BlvTrunkReorder(const BlvTrunkReorder&) = delete;
    BlvTrunkReorder& operator=(const BlvTrunkReorder&) = delete;

    void setMaxWaitMs(unsigned ms) { m_max_wait_ms = ms; }
    unsigned maxWaitMs(void) const { return m_max_wait_ms; }

    // A frame with a non-zero sequence number. msg.tg must already be the
    // local TG.
    void push(const std::string& src, uint32_t tg, uint16_t seq,
              MsgUdpAudio_trunk& msg);

    // Deliver everything held for this stream now (talker stop / flush),
    // skipping any gaps. The stream keeps its position, so frames that
    // arrive after the stop with an older sequence number are dropped.
    void flush(const std::string& src, uint32_t tg);

    // Totals per source host, for the status JSON.
    Json::Value statsJson(const std::string& src) const;

  private:
    using Clock = std::chrono::steady_clock;
    using Key   = std::pair<std::string, uint32_t>;

    static const int      JUMP_LIMIT      = 200;   // frames, ~4 s @ 20 ms
    static const size_t   MAX_PENDING     = 32;    // frames held per stream
    static const unsigned IDLE_RESET_MS   = 3000;
    static const unsigned TICK_MS         = 10;

    struct Pending
    {
      uint16_t          seq;
      Clock::time_point arrived;
      MsgUdpAudio_trunk msg;
    };

    struct Stream
    {
      bool                       active = false;
      uint16_t                   next = 0;      // next sequence number due
      int64_t                    ext_next = 0;  // same, unwrapped
      std::map<int64_t, Pending> pending;       // keyed by unwrapped seq
      Clock::time_point          last_rx;
      Stats                      stats;
    };

    Deliver               m_deliver;
    unsigned              m_max_wait_ms = 60;
    std::map<Key, Stream> m_streams;
    Async::Timer          m_timer;

    void deliver(const Key& key, Stream& st, MsgUdpAudio_trunk& msg);
    void drain(const Key& key, Stream& st);
    void skipGap(const Key& key, Stream& st);
    void flushAll(const Key& key, Stream& st);
    Clock::time_point oldestArrival(const Stream& st) const;
    void updateTimer(void);
    void onTimer(Async::Timer* t);
};

#endif /* BLV_TRUNK_REORDER_INCLUDED */
