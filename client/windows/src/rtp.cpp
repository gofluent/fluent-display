#include "rtp.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fd {

namespace {

uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void AppendStartCodeAndNal(std::vector<uint8_t>& out, const uint8_t* nal, size_t size) {
    out.insert(out.end(), {0x00, 0x00, 0x00, 0x01});
    out.insert(out.end(), nal, nal + size);
}

}  // namespace

bool ParseRtpPacketV1(const uint8_t* data, size_t size, RtpPacketView& out, std::string* error) {
    if (data == nullptr || size < 12) {
        if (error != nullptr) {
            *error = "RTP-packet korter dan 12 bytes";
        }
        return false;
    }
    if (data[0] != 0x80) {
        if (error != nullptr) {
            *error = Format("ongeldige RTP byte0 0x%02X (verwacht 0x80: V=2,P=0,X=0,CC=0)", data[0]);
        }
        return false;
    }
    if (size == 12) {
        if (error != nullptr) {
            *error = "RTP-packet zonder payload";
        }
        return false;
    }
    out.payloadType = static_cast<uint8_t>(data[1] & 0x7F);
    out.marker = (data[1] & 0x80) != 0;
    out.sequence = ReadBe16(data + 2);
    out.timestamp = ReadBe32(data + 4);
    out.ssrc = ReadBe32(data + 8);
    out.payload = data + 12;
    out.payloadSize = size - 12;
    return true;
}

// ---------------------------------------------------------------------------
// FrameQueue
// ---------------------------------------------------------------------------

FrameQueue::FrameQueue(Metrics& metrics, size_t capacity) : metrics_(metrics), capacity_(capacity) {
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

FrameQueue::~FrameQueue() {
    if (event_ != nullptr) {
        CloseHandle(event_);
        event_ = nullptr;
    }
}

bool FrameQueue::Push(DecodedFrame&& frame) {
    bool overflowed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (queue_.size() >= capacity_) {
            queue_.pop_front();
            metrics_.framesDropped.fetch_add(1);
            overflowed = true;
        }
        queue_.push_back(std::move(frame));
    }
    if (event_ != nullptr) {
        SetEvent(event_);
    }
    return overflowed;
}

bool FrameQueue::TryPop(DecodedFrame& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) {
        return false;
    }
    out = std::move(queue_.front());
    queue_.pop_front();
    return true;
}

void FrameQueue::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    if (event_ != nullptr) {
        ResetEvent(event_);
    }
}

size_t FrameQueue::Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

// ---------------------------------------------------------------------------
// RtpStats
// ---------------------------------------------------------------------------

RtpStats::RtpStats(Metrics& metrics) : metrics_(metrics) {}

void RtpStats::ResetSession() {
    haveSeq_ = false;
    highestExt_ = 0;
    baseExt_ = 0;
    unique_ = 0;
    lost_ = 0;
    bytes_ = 0;
    completedFrames_ = 0;
    intervalBaseUnique_ = 0;
    intervalBaseLost_ = 0;
    intervalBaseBytes_ = 0;
    intervalBaseFrames_ = 0;
    intervalStartUs_ = NowUs();
    haveJitter_ = false;
    jitter_ = 0.0;
}

void RtpStats::ResetStream(int64_t nowUs) {
    haveSeq_ = false;
    highestExt_ = 0;
    baseExt_ = 0;
    intervalBaseUnique_ = unique_;
    intervalBaseLost_ = lost_;
    intervalBaseBytes_ = bytes_;
    intervalBaseFrames_ = completedFrames_;
    intervalStartUs_ = nowUs;
    haveJitter_ = false;
    jitter_ = 0.0;
    metrics_.jitterMs = 0.0;
    metrics_.lossPercent = 0.0;
    metrics_.recvFps = 0.0;
    metrics_.recvBitrateKbps = 0.0;
}

bool RtpStats::OnPacket(uint16_t seq, uint32_t timestamp, size_t packetBytes, int64_t arrivalUs, uint32_t& gap) {
    gap = 0;
    if (!haveSeq_) {
        haveSeq_ = true;
        highestExt_ = baseExt_ = static_cast<int64_t>(seq);
        ++unique_;
        bytes_ += packetBytes;
        const int64_t arrival90 = (arrivalUs * 90) / 1000;
        prevArrival90_ = arrival90;
        prevTimestamp_ = timestamp;
        haveJitter_ = true;
        return true;
    }

    int64_t ext = (highestExt_ & ~static_cast<int64_t>(0xFFFF)) | static_cast<int64_t>(seq);
    if (ext + 32768 < highestExt_) {
        ext += 65536;
    } else if (ext > highestExt_ + 32768) {
        ext -= 65536;
    }
    if (ext <= highestExt_) {
        // Duplicaat of te laat gearriveerd packet: niet dubbel meetellen.
        return false;
    }
    const int64_t missing = ext - highestExt_ - 1;
    if (missing > 0) {
        gap = static_cast<uint32_t>(std::min<int64_t>(missing, 1000000));
        lost_ += static_cast<uint64_t>(missing);
    }
    highestExt_ = ext;
    ++unique_;
    bytes_ += packetBytes;

    if (haveJitter_) {
        const int64_t arrival90 = (arrivalUs * 90) / 1000;
        const int64_t arrivalDelta = arrival90 - prevArrival90_;
        const int64_t timestampDelta = static_cast<int64_t>(static_cast<int32_t>(timestamp - prevTimestamp_));
        const double d = static_cast<double>(arrivalDelta - timestampDelta);
        jitter_ += (std::fabs(d) - jitter_) / 16.0;
        prevArrival90_ = arrival90;
        prevTimestamp_ = timestamp;
    }
    return true;
}

void RtpStats::RecordCompletedFrame() {
    ++completedFrames_;
}

void RtpStats::EndInterval(int64_t nowUs) {
    const int64_t elapsedUs = nowUs - intervalStartUs_;
    if (elapsedUs < 500000) {
        return;
    }
    const uint64_t expectedNow = unique_ + lost_;
    const uint64_t expectedBase = intervalBaseUnique_ + intervalBaseLost_;
    const uint64_t expectedDelta = expectedNow >= expectedBase ? expectedNow - expectedBase : 0;
    const uint64_t uniqueDelta = unique_ >= intervalBaseUnique_ ? unique_ - intervalBaseUnique_ : 0;
    const uint64_t bytesDelta = bytes_ >= intervalBaseBytes_ ? bytes_ - intervalBaseBytes_ : 0;
    const uint64_t framesDelta = completedFrames_ >= intervalBaseFrames_ ? completedFrames_ - intervalBaseFrames_ : 0;

    double lossPct = 0.0;
    if (expectedDelta > 0) {
        const uint64_t lostDelta = expectedDelta > uniqueDelta ? expectedDelta - uniqueDelta : 0;
        lossPct = std::min(100.0, (static_cast<double>(lostDelta) * 100.0) / static_cast<double>(expectedDelta));
    }
    const double elapsedMs = static_cast<double>(elapsedUs) / 1000.0;
    metrics_.lossPercent = lossPct;
    metrics_.rtpPacketsLost = lost_;
    metrics_.jitterMs = jitter_ / 90.0;
    metrics_.recvFps = (static_cast<double>(framesDelta) * 1000000.0) / static_cast<double>(elapsedUs);
    if (framesDelta > 0) {
        double peak = metrics_.recvFpsPeak.load();
        const double fps = metrics_.recvFps.load();
        while (fps > peak && !metrics_.recvFpsPeak.compare_exchange_weak(peak, fps)) {
        }
    }
    metrics_.recvBitrateKbps = elapsedMs > 0.0 ? (static_cast<double>(bytesDelta) * 8.0) / elapsedMs : 0.0;

    intervalBaseUnique_ = unique_;
    intervalBaseLost_ = lost_;
    intervalBaseBytes_ = bytes_;
    intervalBaseFrames_ = completedFrames_;
    intervalStartUs_ = nowUs;
}

// ---------------------------------------------------------------------------
// RtpDepacketizer
// ---------------------------------------------------------------------------

RtpDepacketizer::RtpDepacketizer(Metrics& metrics) : metrics_(metrics) {}

void RtpDepacketizer::Reset(VideoCodec codec) {
    codec_ = codec;
    h264Sps_.clear();
    h264Pps_.clear();
    hevcVps_.clear();
    hevcSps_.clear();
    hevcPps_.clear();
    ++paramVersion_;
    started_ = false;
    active_ = false;
    corrupt_ = false;
    auTimestamp_ = 0;
    auKeyframe_ = false;
    nals_.clear();
    auBytes_ = 0;
    fuActive_ = false;
    fuNal_.clear();
    fuType_ = 0;
    keyframeRequested_ = true;
    awaitingKeyframe_ = true;
    resetDecoderOnNextKeyframe_ = true;
    discardedLogCount_ = 0;
}

void RtpDepacketizer::SetStreamInfo(int width, int height, int fps) {
    width_ = width;
    height_ = height;
    fps_ = fps;
}

void RtpDepacketizer::NotifyPacketLoss() {
    keyframeRequested_ = true;
    // Na echt verlies: alle niet-IDR-frames weggooien tot een keyframe is gedecodeerd, en de
    // decoder bij dat keyframe eerst flushen/resetten zodat corrupte referentieframes verdwijnen.
    awaitingKeyframe_ = true;
    resetDecoderOnNextKeyframe_ = true;
    if (active_ && !corrupt_) {
        MarkCorrupt("RTP packetverlies (seq-gap)");
    }
}

bool RtpDepacketizer::ConsumeKeyframeRequest() {
    const bool value = keyframeRequested_;
    keyframeRequested_ = false;
    return value;
}

bool RtpDepacketizer::HasParameterSets() const {
    if (codec_ == VideoCodec::H264) {
        return !h264Sps_.empty() && !h264Pps_.empty();
    }
    return !hevcVps_.empty() && !hevcSps_.empty() && !hevcPps_.empty();
}

void RtpDepacketizer::StartAssembly(uint32_t timestamp) {
    started_ = true;
    active_ = true;
    corrupt_ = false;
    auTimestamp_ = timestamp;
    auKeyframe_ = false;
    nals_.clear();
    auBytes_ = 0;
    fuActive_ = false;
    fuNal_.clear();
    fuType_ = 0;
}

void RtpDepacketizer::MarkCorrupt(const char* reason) {
    if (corrupt_) {
        return;
    }
    corrupt_ = true;
    keyframeRequested_ = true;
    awaitingKeyframe_ = true;
    resetDecoderOnNextKeyframe_ = true;
    metrics_.corruptFramesDropped.fetch_add(1);
    nals_.clear();
    auBytes_ = 0;
    fuActive_ = false;
    fuNal_.clear();
    if (corruptLogCount_ < 20 || (corruptLogCount_ % 100) == 0) {
        LogWarn(Format("RTP-depacketizer: access unit verworpen (%s); keyframe aangevraagd", reason != nullptr ? reason : "onbekend"));
    }
    ++corruptLogCount_;
}

void RtpDepacketizer::DropCurrent(const char* reason) {
    // Elke onvolledige/corrupte AU betekent verlies van referentiemateriaal: tot een nieuw
    // keyframe mogen geen deltaframes meer naar de decoder.
    awaitingKeyframe_ = true;
    resetDecoderOnNextKeyframe_ = true;
    if (!corrupt_) {
        keyframeRequested_ = true;
        metrics_.corruptFramesDropped.fetch_add(1);
        if (corruptLogCount_ < 20 || (corruptLogCount_ % 100) == 0) {
            LogWarn(Format("RTP-depacketizer: onvolledige access unit verworpen (%s); keyframe aangevraagd", reason != nullptr ? reason : "onbekend"));
        }
        ++corruptLogCount_;
    }
    active_ = false;
    corrupt_ = false;
    fuActive_ = false;
    nals_.clear();
    auBytes_ = 0;
    auKeyframe_ = false;
    fuNal_.clear();
    fuType_ = 0;
}

void RtpDepacketizer::StoreParameterSet(std::vector<uint8_t>& slot, const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) {
        return;
    }
    if (slot.size() == size && std::memcmp(slot.data(), data, size) == 0) {
        return;
    }
    slot.assign(data, data + size);
    ++paramVersion_;
    LogInfo(Format("RTP-depacketizer: parameter-set bijgewerkt (%s, %zu bytes, configversie %u)",
                   codec_ == VideoCodec::H264 ? "H.264" : "HEVC", size, paramVersion_));
}

std::vector<uint8_t> RtpDepacketizer::BuildParameterSets() const {
    std::vector<uint8_t> out;
    if (codec_ == VideoCodec::H264) {
        if (h264Sps_.empty() || h264Pps_.empty()) {
            return out;
        }
        AppendStartCodeAndNal(out, h264Sps_.data(), h264Sps_.size());
        AppendStartCodeAndNal(out, h264Pps_.data(), h264Pps_.size());
    } else {
        if (hevcVps_.empty() || hevcSps_.empty() || hevcPps_.empty()) {
            return out;
        }
        AppendStartCodeAndNal(out, hevcVps_.data(), hevcVps_.size());
        AppendStartCodeAndNal(out, hevcSps_.data(), hevcSps_.size());
        AppendStartCodeAndNal(out, hevcPps_.data(), hevcPps_.size());
    }
    return out;
}

bool RtpDepacketizer::AppendNal(std::vector<uint8_t>&& nal) {
    if (nal.empty()) {
        return false;
    }
    if (nal.size() > kMaxNalBytes) {
        MarkCorrupt("NAL groter dan limiet");
        return false;
    }
    if (nals_.size() >= kMaxNalsPerFrame) {
        MarkCorrupt("te veel NALs in access unit");
        return false;
    }
    if (auBytes_ + 4 + nal.size() > kMaxAccessUnitBytes) {
        MarkCorrupt("access unit groter dan 4 MiB");
        return false;
    }
    auBytes_ += 4 + nal.size();
    nals_.push_back(std::move(nal));
    return true;
}

void RtpDepacketizer::AcceptCompleteNal(std::vector<uint8_t>&& nal) {
    if (nal.empty()) {
        return;
    }
    if (codec_ == VideoCodec::H264) {
        const uint8_t type = static_cast<uint8_t>(nal[0] & 0x1F);
        if (type == 7) {
            StoreParameterSet(h264Sps_, nal.data(), nal.size());
        } else if (type == 8) {
            StoreParameterSet(h264Pps_, nal.data(), nal.size());
        } else if (type == 5) {
            auKeyframe_ = true;
        }
    } else {
        if (nal.size() < 2) {
            MarkCorrupt("HEVC-NAL korter dan 2 bytes");
            return;
        }
        const uint8_t type = static_cast<uint8_t>((nal[0] >> 1) & 0x3F);
        if (type == 32) {
            StoreParameterSet(hevcVps_, nal.data(), nal.size());
        } else if (type == 33) {
            StoreParameterSet(hevcSps_, nal.data(), nal.size());
        } else if (type == 34) {
            StoreParameterSet(hevcPps_, nal.data(), nal.size());
        } else if (type >= 16 && type <= 21) {
            auKeyframe_ = true;
        }
    }
    AppendNal(std::move(nal));
}

void RtpDepacketizer::HandleFuStart(const uint8_t* header, size_t headerSize, const uint8_t* fragment,
                                   size_t fragmentSize, uint8_t nalType, bool end) {
    if (fuActive_) {
        MarkCorrupt("FU-start terwijl vorige FU nog open is");
        return;
    }
    if (headerSize + fragmentSize > kMaxNalBytes) {
        MarkCorrupt("FU-NAL groter dan limiet");
        return;
    }
    fuNal_.clear();
    fuNal_.reserve(headerSize + fragmentSize);
    fuNal_.insert(fuNal_.end(), header, header + headerSize);
    fuNal_.insert(fuNal_.end(), fragment, fragment + fragmentSize);
    fuType_ = nalType;
    if (end) {
        fuActive_ = false;
        std::vector<uint8_t> nal = std::move(fuNal_);
        fuNal_.clear();
        AcceptCompleteNal(std::move(nal));
    } else {
        fuActive_ = true;
    }
}

void RtpDepacketizer::HandleFuContinuation(const uint8_t* fragment, size_t fragmentSize, uint8_t nalType, bool end) {
    if (!fuActive_ || nalType != fuType_) {
        MarkCorrupt("FU-continuatie zonder geldige start");
        return;
    }
    if (fuNal_.size() + fragmentSize > kMaxNalBytes) {
        MarkCorrupt("FU-NAL groter dan limiet");
        return;
    }
    fuNal_.insert(fuNal_.end(), fragment, fragment + fragmentSize);
    if (end) {
        fuActive_ = false;
        std::vector<uint8_t> nal = std::move(fuNal_);
        fuNal_.clear();
        AcceptCompleteNal(std::move(nal));
    }
}

bool RtpDepacketizer::HandleH264(const RtpPacketView& packet) {
    const uint8_t* p = packet.payload;
    const size_t n = packet.payloadSize;
    if (p == nullptr || n < 1) {
        MarkCorrupt("lege H.264 RTP-payload");
        return false;
    }
    const uint8_t b0 = p[0];
    if ((b0 & 0x80) != 0) {
        MarkCorrupt("H.264 forbidden_zero_bit gezet");
        return false;
    }
    const uint8_t type = static_cast<uint8_t>(b0 & 0x1F);
    if (type >= 1 && type <= 23) {
        if (fuActive_) {
            MarkCorrupt("single NAL tijdens open FU-A");
            return false;
        }
        AcceptCompleteNal(std::vector<uint8_t>(p, p + n));
        return true;
    }
    if (type == 28) {
        if (n < 3) {
            MarkCorrupt("FU-A te kort");
            return false;
        }
        const uint8_t fuHeader = p[1];
        const bool start = (fuHeader & 0x80) != 0;
        const bool end = (fuHeader & 0x40) != 0;
        const bool reserved = (fuHeader & 0x20) != 0;
        const uint8_t fuType = static_cast<uint8_t>(fuHeader & 0x1F);
        if (reserved) {
            MarkCorrupt("FU-A reserved bit gezet");
            return false;
        }
        if (fuType < 1 || fuType > 23) {
            // FU-A mag alleen gedefinieerde NAL-types 1-23 bevatten.
            MarkCorrupt("ongeldig FU-A NAL-type");
            return false;
        }
        const uint8_t reconstructed = static_cast<uint8_t>((b0 & 0xE0) | fuType);
        if (start) {
            HandleFuStart(&reconstructed, 1, p + 2, n - 2, fuType, end);
            return !corrupt_;
        }
        HandleFuContinuation(p + 2, n - 2, fuType, end);
        return !corrupt_;
    }
    MarkCorrupt("niet-ondersteund H.264 RTP-payloadtype (alleen single NAL en FU-A)");
    return false;
}

bool RtpDepacketizer::HandleHevc(const RtpPacketView& packet) {
    const uint8_t* p = packet.payload;
    const size_t n = packet.payloadSize;
    if (p == nullptr || n < 2) {
        MarkCorrupt("HEVC RTP-payload korter dan 2 bytes");
        return false;
    }
    if ((p[0] & 0x80) != 0) {
        MarkCorrupt("HEVC forbidden_zero_bit gezet");
        return false;
    }
    const uint8_t type = static_cast<uint8_t>((p[0] >> 1) & 0x3F);
    if (type <= 47) {
        if (fuActive_) {
            MarkCorrupt("single NAL tijdens open FU");
            return false;
        }
        AcceptCompleteNal(std::vector<uint8_t>(p, p + n));
        return true;
    }
    if (type == 49) {
        if (n < 4) {
            MarkCorrupt("HEVC-FU te kort");
            return false;
        }
        const uint8_t fuHeader = p[2];
        const bool start = (fuHeader & 0x80) != 0;
        const bool end = (fuHeader & 0x40) != 0;
        const uint8_t fuType = static_cast<uint8_t>(fuHeader & 0x3F);
        if (fuType > 47) {
            MarkCorrupt("ongeldig HEVC FU-type");
            return false;
        }
        uint8_t header[2] = {
            static_cast<uint8_t>((p[0] & 0x81) | (fuType << 1)),
            p[1],
        };
        if (start) {
            HandleFuStart(header, 2, p + 3, n - 3, fuType, end);
            return !corrupt_;
        }
        HandleFuContinuation(p + 3, n - 3, fuType, end);
        return !corrupt_;
    }
    MarkCorrupt("niet-ondersteund HEVC RTP-payloadtype (alleen single NAL en FU)");
    return false;
}

std::optional<DecodedFrame> RtpDepacketizer::FinishAssembly() {
    if (corrupt_ || !active_ || nals_.empty() || fuActive_) {
        DropCurrent(nullptr);
        return std::nullopt;
    }
    if (awaitingKeyframe_ && !auKeyframe_) {
        // Na packetverlies/reorder-gat: deltaframes niet aan de decoder aanbieden; wacht op IDR/IRAP.
        metrics_.framesDiscardedPreKeyframe.fetch_add(1);
        if (discardedLogCount_ < 5 || (discardedLogCount_ % 100) == 0) {
            LogInfo("RTP-depacketizer: niet-keyframe genegeerd in afwachting van keyframe na verlies");
        }
        ++discardedLogCount_;
        active_ = false;
        corrupt_ = false;
        fuActive_ = false;
        nals_.clear();
        auBytes_ = 0;
        auKeyframe_ = false;
        fuNal_.clear();
        fuType_ = 0;
        return std::nullopt;
    }
    DecodedFrame frame;
    frame.annexB.reserve(auBytes_);
    for (const auto& nal : nals_) {
        AppendStartCodeAndNal(frame.annexB, nal.data(), nal.size());
    }
    frame.paramSetsAnnexB = BuildParameterSets();
    frame.rtpTimestamp = auTimestamp_;
    frame.receivedQpcUs = NowUs();
    frame.paramVersion = paramVersion_;
    frame.codec = codec_;
    frame.width = width_;
    frame.height = height_;
    frame.fps = fps_;
    frame.keyframe = auKeyframe_;
    frame.decoderResetRequired = auKeyframe_ && resetDecoderOnNextKeyframe_;
    if (auKeyframe_) {
        awaitingKeyframe_ = false;
        resetDecoderOnNextKeyframe_ = false;
    }

    active_ = false;
    corrupt_ = false;
    fuActive_ = false;
    nals_.clear();
    auBytes_ = 0;
    auKeyframe_ = false;
    fuNal_.clear();
    fuType_ = 0;
    return frame;
}

std::optional<DecodedFrame> RtpDepacketizer::OnPacket(const RtpPacketView& packet) {
    if (!active_) {
        StartAssembly(packet.timestamp);
    } else if (packet.timestamp != auTimestamp_) {
        // Vorige access unit eindigde nooit met een markerbit: onvolledig, direct laten vallen.
        DropCurrent("timestamp wisselde zonder markerbit");
        StartAssembly(packet.timestamp);
    }

    if (corrupt_) {
        if (packet.marker) {
            // Corrupte access unit is al geteld; assembly opruimen.
            DropCurrent(nullptr);
        }
        return std::nullopt;
    }

    const bool ok = codec_ == VideoCodec::H264 ? HandleH264(packet) : HandleHevc(packet);
    if (!ok && !corrupt_) {
        MarkCorrupt("payload niet verwerkbaar");
    }

    if (packet.marker) {
        if (corrupt_ || fuActive_ || nals_.empty()) {
            DropCurrent(fuActive_ ? "FU zonder eindfragment bij markerbit" : nullptr);
            return std::nullopt;
        }
        return FinishAssembly();
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// RtpSession
// ---------------------------------------------------------------------------

RtpSession::RtpSession(Metrics& metrics, FrameQueue& queue)
    : metrics_(metrics), queue_(queue), stats_(metrics), depack_(metrics) {}

void RtpSession::ResetReorderState() {
    reorderStarted_ = false;
    lastDeliveredExt_ = -1;
    reorderBuffer_.clear();
}

void RtpSession::ResetSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = false;
    ssrc_ = 0;
    ResetReorderState();
    stats_.ResetSession();
    lostBaseline_ = 0;
    depack_.Reset(codec_);
    depack_.ConsumeKeyframeRequest();
    keyframeRequested_ = false;
    queue_.Clear();
}

void RtpSession::ResetStream(uint32_t ssrc, VideoCodec codec, int width, int height, int fps, int /*bitrateKbps*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    ssrc_ = ssrc;
    codec_ = codec;
    active_ = true;
    ResetReorderState();
    const int64_t now = NowUs();
    stats_.ResetStream(now);
    lostBaseline_ = stats_.LostTotal();
    depack_.Reset(codec);
    depack_.SetStreamInfo(width, height, fps);
    depack_.ConsumeKeyframeRequest();
    queue_.Clear();
    keyframeRequested_ = true;
    metrics_.ssrc = ssrc;
    metrics_.rtpPacketsLost = 0;
    metrics_.lossPercent = 0.0;
    metrics_.jitterMs = 0.0;
    metrics_.recvFps = 0.0;
    metrics_.recvBitrateKbps = 0.0;
    metrics_.queueLatencyMs = 0.0;
    LogInfo(Format("RTP-sessie gereset: ssrc=%u codec=%s %dx%d@%d", ssrc, CodecProtocolName(codec), width, height, fps));
}

void RtpSession::EndStream() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = false;
    ssrc_ = 0;
    ResetReorderState();
    queue_.Clear();
    metrics_.recvFps = 0.0;
    metrics_.recvBitrateKbps = 0.0;
    metrics_.lossPercent = 0.0;
    metrics_.jitterMs = 0.0;
}

void RtpSession::RequestKeyframe() {
    keyframeRequested_ = true;
}

bool RtpSession::ConsumeKeyframeRequest() {
    bool value = keyframeRequested_.exchange(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (depack_.ConsumeKeyframeRequest()) {
            value = true;
        }
    }
    return value;
}

uint32_t RtpSession::CurrentSsrc() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ssrc_;
}

void RtpSession::Tick(int64_t nowUs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_) {
        // Out-of-order packets die hun korte reorder-wachttijd (3 ms) hebben overschreden
        // worden hier alsnog in sequentie vrijgegeven; ontbrekende packets tellen dan als verlies.
        DrainReorderBuffer(nowUs, false);
        stats_.EndInterval(nowUs);
    }
}

void RtpSession::DeliverBufferedPacket(const BufferedRtpPacket& packet) {
    const size_t packetBytes = 12 + packet.payload.size();
    uint32_t gap = 0;
    if (!stats_.OnPacket(packet.sequence, packet.timestamp, packetBytes, packet.arrivalUs, gap)) {
        metrics_.rtpDuplicates.fetch_add(1);
        return;
    }
    metrics_.rtpPacketsReceived.fetch_add(1);
    metrics_.rtpBytesReceived.fetch_add(packetBytes);
    if (gap > 0) {
        if (gapLogCount_ < 10 || (gapLogCount_ % 50) == 0) {
            LogWarn(Format("UDP: RTP seq-gap van %u packet(s) bij seq=%u ts=%u -> keyframe aangevraagd; deltaframes worden genegeerd tot keyframe",
                           gap, packet.sequence, packet.timestamp));
        }
        ++gapLogCount_;
        metrics_.rtpPacketsLost = stats_.LostTotal() >= lostBaseline_ ? stats_.LostTotal() - lostBaseline_ : stats_.LostTotal();
        depack_.NotifyPacketLoss();
        keyframeRequested_ = true;
    }

    RtpPacketView view;
    view.payloadType = packet.payloadType;
    view.marker = packet.marker;
    view.sequence = packet.sequence;
    view.timestamp = packet.timestamp;
    view.ssrc = packet.ssrc;
    view.payload = packet.payload.data();
    view.payloadSize = packet.payload.size();

    const std::optional<DecodedFrame> frame = depack_.OnPacket(view);
    if (depack_.ConsumeKeyframeRequest()) {
        keyframeRequested_ = true;
    }
    if (frame.has_value()) {
        DecodedFrame out = *frame;
        // Ontvangsttijd voor queue-latency op het moment dat de AU compleet is.
        out.receivedQpcUs = packet.arrivalUs;
        stats_.RecordCompletedFrame();
        metrics_.framesReceived.fetch_add(1);
        if (out.keyframe) {
            metrics_.keyFramesReceived.fetch_add(1);
        }
        const bool overflowed = queue_.Push(std::move(out));
        if (overflowed) {
            keyframeRequested_ = true;
            if (queueOverflowLogCount_ < 10 || (queueOverflowLogCount_ % 100) == 0) {
                LogWarn("framewachtrij vol (max. 2 access units): oudste frame laten vallen; keyframe aangevraagd");
            }
            ++queueOverflowLogCount_;
        }
    }
    stats_.EndInterval(packet.arrivalUs);
}

void RtpSession::DrainReorderBuffer(int64_t nowUs, bool forceAll) {
    while (!reorderBuffer_.empty()) {
        auto it = reorderBuffer_.begin();
        const bool contiguous = (it->first == lastDeliveredExt_ + 1);
        const bool aged = (nowUs - it->second.arrivalUs) >= kMaxReorderDelayUs;
        const bool full = reorderBuffer_.size() >= kMaxReorderPackets;
        if (!contiguous && !aged && !full && !forceAll) {
            break;
        }
        BufferedRtpPacket packet = std::move(it->second);
        reorderBuffer_.erase(it);
        lastDeliveredExt_ = packet.extSeq;
        DeliverBufferedPacket(packet);
    }
}

void RtpSession::OnDatagram(const uint8_t* data, size_t size, int64_t arrivalUs) {
    RtpPacketView packet;
    std::string parseError;
    if (!ParseRtpPacketV1(data, size, packet, &parseError)) {
        metrics_.rtpInvalidPackets.fetch_add(1);
        if (invalidLogCount_ < 10) {
            LogWarn("UDP: ongeldig RTP-packet genegeerd: " + parseError);
        }
        ++invalidLogCount_;
        return;
    }
    // Protocol: max. 1400 bytes per RTP-packet; ruimere bovengrens voorkomt dat een
    // afwijkend packet de vaste receive-buffer laat overlopen.
    if (packet.payloadSize > 1500) {
        metrics_.rtpInvalidPackets.fetch_add(1);
        if (invalidLogCount_ < 10) {
            LogWarn(Format("UDP: RTP-packet met te grote payload (%zu bytes) genegeerd", packet.payloadSize));
        }
        ++invalidLogCount_;
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
        return;
    }
    const uint8_t expectedPt = CodecRtpPayloadType(codec_);
    if (packet.ssrc != ssrc_ || packet.payloadType != expectedPt) {
        metrics_.rtpInvalidPackets.fetch_add(1);
        if (invalidLogCount_ < 10) {
            LogWarn(Format("UDP: RTP-packet genegeerd: ssrc=0x%08X (verwacht 0x%08X) PT=%u (verwacht %u)",
                           packet.ssrc, ssrc_, packet.payloadType, expectedPt));
        }
        ++invalidLogCount_;
        return;
    }

    BufferedRtpPacket buffered;
    buffered.payloadType = packet.payloadType;
    buffered.marker = packet.marker;
    buffered.sequence = packet.sequence;
    buffered.timestamp = packet.timestamp;
    buffered.ssrc = packet.ssrc;
    buffered.payload.assign(packet.payload, packet.payload + packet.payloadSize);
    buffered.arrivalUs = arrivalUs;

    if (!reorderStarted_) {
        // Eerste packet van de stream direct doorgeven; volgende packets worden op volgorde
        // gehouden met een korte reorderbuffer.
        reorderStarted_ = true;
        buffered.extSeq = static_cast<int64_t>(packet.sequence);
        lastDeliveredExt_ = buffered.extSeq;
        DeliverBufferedPacket(buffered);
        DrainReorderBuffer(arrivalUs, false);
        return;
    }

    const uint16_t expectedSeq = static_cast<uint16_t>(lastDeliveredExt_ + 1);
    const int16_t delta = static_cast<int16_t>(static_cast<uint16_t>(packet.sequence - expectedSeq));
    if (delta < 0) {
        // Al geleverd (duplicaat) of te laat gearriveerd packet.
        metrics_.rtpDuplicates.fetch_add(1);
        return;
    }
    buffered.extSeq = lastDeliveredExt_ + 1 + delta;
    if (reorderBuffer_.find(buffered.extSeq) != reorderBuffer_.end()) {
        metrics_.rtpDuplicates.fetch_add(1);
        return;
    }
    if (delta == 0) {
        lastDeliveredExt_ = buffered.extSeq;
        DeliverBufferedPacket(buffered);
    } else {
        // Packet is voor op het verwachte sequencenummer: kort bufferen (max. 3 packets / 3 ms).
        reorderBuffer_.emplace(buffered.extSeq, std::move(buffered));
    }
    DrainReorderBuffer(arrivalUs, false);
}

// ---------------------------------------------------------------------------
// UdpReceiver
// ---------------------------------------------------------------------------

UdpReceiver::UdpReceiver(Metrics& metrics, RtpSession& session) : metrics_(metrics), session_(session) {}

UdpReceiver::~UdpReceiver() {
    Stop();
}

bool UdpReceiver::Start(uint16_t& boundPort, std::string& error) {
    if (running_.load()) {
        boundPort = boundPort_;
        return true;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = Format("UDP socket() mislukt: WSA %d", WSAGetLastError());
        return false;
    }
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;  // ephemeral
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        error = Format("UDP bind() mislukt: WSA %d", WSAGetLastError());
        closesocket(s);
        return false;
    }
    sockaddr_in bound = {};
    int boundLen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) == SOCKET_ERROR) {
        error = Format("UDP getsockname() mislukt: WSA %d", WSAGetLastError());
        closesocket(s);
        return false;
    }
    // Grotere receive-buffer tegen bursts van keyframes (best effort).
    int rcvBuf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    sock_ = s;
    boundPort_ = ntohs(bound.sin_port);
    boundPort = boundPort_;
    running_ = true;
    thread_ = std::thread(&UdpReceiver::ThreadMain, this);
    LogInfo(Format("UDP-ontvanger gebonden op 0.0.0.0:%u (ephemeral)", boundPort_));
    return true;
}

void UdpReceiver::Stop() {
    running_ = false;
    if (thread_.joinable()) {
        thread_.join();
    }
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

void UdpReceiver::ThreadMain() {
    std::vector<uint8_t> buffer(65536);
    int64_t lastTickUs = NowUs();
    int64_t lastLogUs = lastTickUs;
    uint64_t datagrams = 0;
    while (running_.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(sock_, &readSet);
        timeval tv = {};
        tv.tv_sec = 0;
        tv.tv_usec = 1000;  // 1 ms: reorderbuffer van max. 3 ms kan zo nauwkeurig vrijgeven
        const int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (ready > 0 && FD_ISSET(sock_, &readSet)) {
            while (running_.load()) {
                sockaddr_in from = {};
                int fromLen = sizeof(from);
                const int n = recvfrom(sock_, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                       reinterpret_cast<sockaddr*>(&from), &fromLen);
                if (n == SOCKET_ERROR) {
                    const int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) {
                        break;
                    }
                    if (err == WSAECONNRESET || err == WSAEMSGSIZE) {
                        // ICMP port unreachable of afgekapt datagram: negeren, blijven lopen.
                        continue;
                    }
                    LogWarn(Format("UDP recvfrom() fout: WSA %d", err));
                    break;
                }
                const int64_t arrivalUs = NowUs();
                ++datagrams;
                session_.OnDatagram(buffer.data(), static_cast<size_t>(n), arrivalUs);
            }
        }
        const int64_t nowUs = NowUs();
        if (nowUs - lastLogUs >= 2000000) {
            if (datagrams > 0) {
                LogInfo(Format("UDP-ontvanger actief: %llu datagrams ontvangen, %llu valide RTP, %llu ongeldig, %llu verloren",
                               static_cast<unsigned long long>(datagrams),
                               static_cast<unsigned long long>(metrics_.rtpPacketsReceived.load()),
                               static_cast<unsigned long long>(metrics_.rtpInvalidPackets.load()),
                               static_cast<unsigned long long>(metrics_.rtpPacketsLost.load())));
            }
            lastLogUs = nowUs;
        }
        if (nowUs - lastTickUs >= 1000) {
            session_.Tick(nowUs);
            lastTickUs = nowUs;
        }
        // Houd de teller niet onbeperkt oplopen bij lange sessies; alleen diagnostiek.
    }
}

}  // namespace fd
