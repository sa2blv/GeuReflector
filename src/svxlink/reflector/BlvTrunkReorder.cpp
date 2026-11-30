/**
@file    BlvTrunkReorder.cpp
@brief   Receive-side reorder buffer for BLV (UDP) trunk audio
@date    2026-11-30

See BlvTrunkReorder.h.
*/

#include "BlvTrunkReorder.h"

#include <Log.h>


int BlvTrunkReorder::seqDiff(uint16_t a, uint16_t b)
{
  const int RING = 65535;
  int d = (static_cast<int>(a) - static_cast<int>(b)) % RING;
  if (d > RING / 2)  { d -= RING; }
  if (d < -RING / 2) { d += RING; }
  return d;
} /* BlvTrunkReorder::seqDiff */


BlvTrunkReorder::BlvTrunkReorder(Deliver deliver)
  : m_deliver(std::move(deliver)),
    m_timer(TICK_MS, Async::Timer::TYPE_PERIODIC, false)
{
  m_timer.expired.connect(sigc::mem_fun(*this, &BlvTrunkReorder::onTimer));
} /* BlvTrunkReorder::BlvTrunkReorder */


BlvTrunkReorder::~BlvTrunkReorder(void)
{
  m_timer.setEnable(false);
} /* BlvTrunkReorder::~BlvTrunkReorder */


void BlvTrunkReorder::push(const std::string& src, uint32_t tg, uint16_t seq,
                           MsgUdpAudio_trunk& msg)
{
  const Clock::time_point now = Clock::now();
  const Key key(src, tg);
  Stream& st = m_streams[key];

  if (!st.active)
  {
    // New stream: the frame before this one may still be on its way.
    st.active = true;
    st.next = prevSeq(seq);
  }
  else if (now - st.last_rx > std::chrono::milliseconds(IDLE_RESET_MS))
  {
    // After a pause the sender's numbers normally just continue. A step
    // backwards (or a big jump) means it restarted: start over.
    flushAll(key, st);
    const int d0 = seqDiff(seq, st.next);
    if ((d0 < 0) || (d0 > JUMP_LIMIT))
    {
      st.stats.resync++;
      st.next = prevSeq(seq);
    }
  }
  st.last_rx = now;

  int d = seqDiff(seq, st.next);
  if ((d < -JUMP_LIMIT) || (d > JUMP_LIMIT))
  {
    // Sender restarted or a long outage: deliver what we hold and follow
    // the new sequence.
    geulog::info("trunk", "BLV trunk ", src, " TG #", tg,
                 ": sequence jump ", st.next, " -> ", seq, ", resync");
    flushAll(key, st);
    st.stats.resync++;
    st.next = seq;
    d = 0;
  }

  if (d < 0)
  {
    st.stats.late++;
    geulog::debug("trunk", "BLV trunk ", src, " TG #", tg,
                  ": dropping late frame seq ", seq, " (expected ", st.next,
                  ")");
    return;
  }

  const int64_t ext = st.ext_next + d;
  if (st.pending.count(ext) > 0)
  {
    st.stats.dup++;
    return;
  }

  if (d == 0)
  {
    deliver(key, st, msg);
    drain(key, st);
  }
  else
  {
    st.stats.held++;
    st.pending.emplace(ext, Pending{seq, now, msg});
    if (st.pending.size() > MAX_PENDING)
    {
      skipGap(key, st);
    }
  }
  updateTimer();
} /* BlvTrunkReorder::push */


void BlvTrunkReorder::flush(const std::string& src, uint32_t tg)
{
  auto it = m_streams.find(Key(src, tg));
  if (it == m_streams.end())
  {
    return;
  }
  flushAll(it->first, it->second);
  updateTimer();
} /* BlvTrunkReorder::flush */


Json::Value BlvTrunkReorder::statsJson(const std::string& src) const
{
  Stats sum;
  for (const auto& kv : m_streams)
  {
    if (kv.first.first != src) continue;
    const Stats& s = kv.second.stats;
    sum.delivered += s.delivered;
    sum.held      += s.held;
    sum.lost      += s.lost;
    sum.late      += s.late;
    sum.dup       += s.dup;
    sum.resync    += s.resync;
  }
  Json::Value j(Json::objectValue);
  j["delivered"] = Json::UInt64(sum.delivered);
  j["reordered"] = Json::UInt64(sum.held);
  j["lost"]      = Json::UInt64(sum.lost);
  j["late"]      = Json::UInt64(sum.late);
  j["duplicate"] = Json::UInt64(sum.dup);
  j["resync"]    = Json::UInt64(sum.resync);
  return j;
} /* BlvTrunkReorder::statsJson */


void BlvTrunkReorder::deliver(const Key& key, Stream& st,
                              MsgUdpAudio_trunk& msg)
{
  st.next = nextSeq(st.next);
  st.ext_next++;
  st.stats.delivered++;
  m_deliver(key.first, msg);
} /* BlvTrunkReorder::deliver */


void BlvTrunkReorder::drain(const Key& key, Stream& st)
{
  while (!st.pending.empty() && (st.pending.begin()->first == st.ext_next))
  {
    Pending p = std::move(st.pending.begin()->second);
    st.pending.erase(st.pending.begin());
    deliver(key, st, p.msg);
  }
} /* BlvTrunkReorder::drain */


void BlvTrunkReorder::skipGap(const Key& key, Stream& st)
{
  if (st.pending.empty()) return;
  auto first = st.pending.begin();
  const int64_t missing = first->first - st.ext_next;
  if (missing > 0)
  {
    st.stats.lost += missing;
    geulog::debug("trunk", "BLV trunk ", key.first, " TG #", key.second,
                  ": ", missing, " frame(s) lost before seq ",
                  first->second.seq);
  }
  st.ext_next = first->first;
  st.next = first->second.seq;
  drain(key, st);
} /* BlvTrunkReorder::skipGap */


void BlvTrunkReorder::flushAll(const Key& key, Stream& st)
{
  while (!st.pending.empty())
  {
    skipGap(key, st);
  }
} /* BlvTrunkReorder::flushAll */


BlvTrunkReorder::Clock::time_point
BlvTrunkReorder::oldestArrival(const Stream& st) const
{
  Clock::time_point oldest = Clock::time_point::max();
  for (const auto& kv : st.pending)
  {
    if (kv.second.arrived < oldest) oldest = kv.second.arrived;
  }
  return oldest;
} /* BlvTrunkReorder::oldestArrival */


void BlvTrunkReorder::updateTimer(void)
{
  bool any = false;
  for (const auto& kv : m_streams)
  {
    if (!kv.second.pending.empty()) { any = true; break; }
  }
  if (any != m_timer.isEnabled())
  {
    m_timer.setEnable(any);
  }
} /* BlvTrunkReorder::updateTimer */


void BlvTrunkReorder::onTimer(Async::Timer*)
{
  const Clock::time_point now = Clock::now();
  const auto max_wait = std::chrono::milliseconds(m_max_wait_ms);
  for (auto& kv : m_streams)
  {
    Stream& st = kv.second;
    // Give up on the gap(s) in front of frames that have waited long
    // enough; whatever follows in order goes out with them.
    while (!st.pending.empty() && (now - oldestArrival(st) >= max_wait))
    {
      skipGap(kv.first, st);
    }
  }
  updateTimer();
} /* BlvTrunkReorder::onTimer */
