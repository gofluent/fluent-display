#pragma once

#include "common.h"

#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fd {

struct RtpPacketView {
    uint8_t payloadType = 0;
    bool marker = false;
    uint16_t sequence = 0;
    uint32_t timestamp = 0;
    uint32_t ssrc = 0;
    const uint8_t* payload = nullptr;
    size_t payloadSize = 0;
};

// Parseert de vaste 12-byte RTP-header uit protocol v1 (V=2, P=0, X=0, CC=0).
bool ParseRtpPacketV1(const uint8_t* data, size_t size, RtpPacketView& out, std::string* error = nullptr);

struct DecodedFrame {
    std::vector<uint8_t> annexB;          // complete access unit met 00 00 00 01-startcodes
    std::vector<uint8_t> paramSetsAnnexB; // SPS/PPS of VPS/SPS/PPS (Annex-B) voor decoderconfiguratie
    uint32_t rtpTimestamp = 0;
    int64_t receivedQpcUs = 0;
    uint32_t paramVersion = 0;
    VideoCodec codec = VideoCodec::H264;
    int width = 0;
    int height = 0;
    int fps = 60;
    bool keyframe = false;
    bool decoderResetRequired = false;  // eerste keyframe na packetverlies: decoder eerst flushen/resetten
};

// Begrensde FIFO (standaard max. 3 frames). Bij overloop valt het oudste frame af.
class FrameQueue {
public:
    explicit FrameQueue(Metrics& metrics, size_t capacity = 2);
    ~FrameQueue();
    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;

    // Retourneert true als er een oud frame is weggegooid wegens overloop.
    bool Push(DecodedFrame&& frame);
    bool TryPop(DecodedFrame& out);
    void Clear();
    size_t Size() const;
    size_t Capacity() const { return capacity_; }
    HANDLE NewFrameEvent() const { return event_; }

private:
    Metrics& metrics_;
    const size_t capacity_;
    mutable std::mutex mutex_;
    std::deque<DecodedFrame> queue_;
    HANDLE event_ = nullptr;
};

// RTP-ontvangststatistieken: seq-gaps, verliespercentage per interval, RFC3550-jitter,
// ontvangen fps en bitrate. Alle waarden zijn echt gemeten op de UDP-socket.
class RtpStats {
public:
    explicit RtpStats(Metrics& metrics);

    void ResetSession();
    void ResetStream(int64_t nowUs);
    // Retourneert false bij een duplicaat/oud packet. gap = aantal ontbrekende sequencenummers.
    bool OnPacket(uint16_t seq, uint32_t timestamp, size_t packetBytes, int64_t arrivalUs, uint32_t& gap);
    void RecordCompletedFrame();
    void EndInterval(int64_t nowUs);

    uint64_t LostTotal() const { return lost_; }
    uint64_t UniqueTotal() const { return unique_; }

private:
    Metrics& metrics_;
    bool haveSeq_ = false;
    int64_t highestExt_ = 0;
    int64_t baseExt_ = 0;
    uint64_t unique_ = 0;
    uint64_t lost_ = 0;
    uint64_t bytes_ = 0;
    uint64_t completedFrames_ = 0;

    uint64_t intervalBaseUnique_ = 0;
    uint64_t intervalBaseLost_ = 0;
    uint64_t intervalBaseBytes_ = 0;
    uint64_t intervalBaseFrames_ = 0;
    int64_t intervalStartUs_ = 0;

    bool haveJitter_ = false;
    int64_t prevArrival90_ = 0;
    uint32_t prevTimestamp_ = 0;
    double jitter_ = 0.0;
};

// RTP-depacketizer voor H.264 (RFC 6184: single NAL + FU-A) en HEVC (RFC 7798: single NAL + FU).
// Bouwt per access unit (tot markerbit) een Annex-B frame en bewaakt de maximale buffergrootte.
class RtpDepacketizer {
public:
    explicit RtpDepacketizer(Metrics& metrics);

    void Reset(VideoCodec codec);
    void SetStreamInfo(int width, int height, int fps);
    void NotifyPacketLoss();
    // Retourneert een compleet frame wanneer dit packet de access unit afsluit (markerbit).
    std::optional<DecodedFrame> OnPacket(const RtpPacketView& packet);

    bool ConsumeKeyframeRequest();
    uint32_t ParamVersion() const { return paramVersion_; }
    bool HasParameterSets() const;
    VideoCodec Codec() const { return codec_; }

    static constexpr size_t kMaxAccessUnitBytes = 4u * 1024u * 1024u;
    static constexpr size_t kMaxNalBytes = 4u * 1024u * 1024u;
    static constexpr size_t kMaxNalsPerFrame = 1024;

private:
    void StartAssembly(uint32_t timestamp);
    void DropCurrent(const char* reason);
    void MarkCorrupt(const char* reason);
    std::optional<DecodedFrame> FinishAssembly();
    bool AppendNal(std::vector<uint8_t>&& nal);
    void AcceptCompleteNal(std::vector<uint8_t>&& nal);
    void StoreParameterSet(std::vector<uint8_t>& slot, const uint8_t* data, size_t size);
    std::vector<uint8_t> BuildParameterSets() const;

    bool HandleH264(const RtpPacketView& packet);
    bool HandleHevc(const RtpPacketView& packet);
    void HandleFuStart(const uint8_t* header, size_t headerSize, const uint8_t* fragment, size_t fragmentSize, uint8_t nalType, bool end);
    void HandleFuContinuation(const uint8_t* fragment, size_t fragmentSize, uint8_t nalType, bool end);

    Metrics& metrics_;
    VideoCodec codec_ = VideoCodec::H264;
    int width_ = 1920;
    int height_ = 1080;
    int fps_ = 60;

    uint32_t paramVersion_ = 1;
    std::vector<uint8_t> h264Sps_;
    std::vector<uint8_t> h264Pps_;
    std::vector<uint8_t> hevcVps_;
    std::vector<uint8_t> hevcSps_;
    std::vector<uint8_t> hevcPps_;

    bool started_ = false;
    bool active_ = false;
    bool corrupt_ = false;
    uint32_t auTimestamp_ = 0;
    bool auKeyframe_ = false;
    std::vector<std::vector<uint8_t>> nals_;
    size_t auBytes_ = 0;

    bool fuActive_ = false;
    std::vector<uint8_t> fuNal_;
    uint8_t fuType_ = 0;

    bool keyframeRequested_ = false;
    uint64_t corruptLogCount_ = 0;

    // Na packetverlies/reorder-gat: geen niet-IDR-frames meer doorlaten tot een keyframe.
    bool awaitingKeyframe_ = true;
    bool resetDecoderOnNextKeyframe_ = true;
    uint64_t discardedLogCount_ = 0;
};

// Combineert RTP-validatie, statistieken, depacketizer en de begrensde framewachtrij.
// Alle methoden zijn thread-safe; OnDatagram/Tick komen uit de UDP-thread, ResetStream/
// EndStream/ConsumeKeyframeRequest uit de controlthread.
class RtpSession {
public:
    RtpSession(Metrics& metrics, FrameQueue& queue);

    void ResetSession();
    void ResetStream(uint32_t ssrc, VideoCodec codec, int width, int height, int fps, int bitrateKbps);
    void EndStream();
    void OnDatagram(const uint8_t* data, size_t size, int64_t arrivalUs);
    void Tick(int64_t nowUs);
    bool ConsumeKeyframeRequest();
    void RequestKeyframe();
    uint32_t CurrentSsrc() const;

private:
    struct BufferedRtpPacket {
        uint8_t payloadType = 0;
        bool marker = false;
        uint16_t sequence = 0;
        uint32_t timestamp = 0;
        uint32_t ssrc = 0;
        std::vector<uint8_t> payload;
        int64_t arrivalUs = 0;
        int64_t extSeq = 0;
    };

    void DeliverBufferedPacket(const BufferedRtpPacket& packet);
    void DrainReorderBuffer(int64_t nowUs, bool forceAll = false);
    void ResetReorderState();

    Metrics& metrics_;
    FrameQueue& queue_;
    mutable std::mutex mutex_;
    bool active_ = false;
    uint32_t ssrc_ = 0;
    VideoCodec codec_ = VideoCodec::H264;
    RtpStats stats_;
    RtpDepacketizer depack_;
    std::atomic<bool> keyframeRequested_{false};
    uint64_t invalidLogCount_ = 0;
    uint64_t gapLogCount_ = 0;
    uint64_t queueOverflowLogCount_ = 0;

    // Kleine RTP-reorderbuffer: out-of-order packets wachten maximaal 3 packets / 3 ms.
    static constexpr size_t kMaxReorderPackets = 3;
    static constexpr int64_t kMaxReorderDelayUs = 3000;
    bool reorderStarted_ = false;
    int64_t lastDeliveredExt_ = -1;
    std::map<int64_t, BufferedRtpPacket> reorderBuffer_;
    uint64_t lostBaseline_ = 0;  // RtpStats-lost bij start van deze stream (voor per-stream feedback)
};

// UDP-ontvanger: bindt 0.0.0.0:0 (ephemeral) en levert datagrams aan RtpSession.
class UdpReceiver {
public:
    UdpReceiver(Metrics& metrics, RtpSession& session);
    ~UdpReceiver();
    UdpReceiver(const UdpReceiver&) = delete;
    UdpReceiver& operator=(const UdpReceiver&) = delete;

    bool Start(uint16_t& boundPort, std::string& error);
    void Stop();
    bool IsRunning() const { return running_.load(); }

private:
    void ThreadMain();
    Metrics& metrics_;
    RtpSession& session_;
    SOCKET sock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::thread thread_;
    uint16_t boundPort_ = 0;
};

}  // namespace fd
