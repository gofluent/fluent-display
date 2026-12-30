// Unit tests voor de Fluent Display Windows-client:
// - JSON en control-framing (4-byte big-endian lengte + UTF-8 JSON)
// - RTP-parsing, H.264 (single NAL + FU-A) en HEVC (single NAL + FU) depacketizers
// - ssrc/PT-validatie, seq-gaps, marker/timestamp-afhandeling, bounded queue

#include "common.h"
#include "protocol.h"
#include "rtp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;
const char* g_currentTest = "";

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        ++g_checks;                                                                                   \
        if (!(cond)) {                                                                                \
            ++g_failures;                                                                             \
            std::printf("  FAIL [%s] %s:%d: %s\n", g_currentTest, __FILE__, __LINE__, #cond);         \
        }                                                                                             \
    } while (false)

#define CHECK_EQ(actual, expected)                                                                    \
    do {                                                                                              \
        ++g_checks;                                                                                   \
        const auto a_ = (actual);                                                                     \
        const auto e_ = (expected);                                                                   \
        if (!(a_ == e_)) {                                                                            \
            ++g_failures;                                                                             \
            std::printf("  FAIL [%s] %s:%d: %s == %s (kreeg %lld, verwacht %lld)\n", g_currentTest,   \
                        __FILE__, __LINE__, #actual, #expected, static_cast<long long>(a_),           \
                        static_cast<long long>(e_));                                                  \
        }                                                                                             \
    } while (false)

using namespace fd;

std::vector<uint8_t> MakeRtp(uint8_t pt, bool marker, uint16_t seq, uint32_t ts, uint32_t ssrc,
                             const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> packet(12 + payload.size());
    packet[0] = 0x80;
    packet[1] = static_cast<uint8_t>((marker ? 0x80 : 0) | (pt & 0x7F));
    packet[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
    packet[3] = static_cast<uint8_t>(seq & 0xFF);
    packet[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
    packet[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
    packet[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
    packet[7] = static_cast<uint8_t>(ts & 0xFF);
    packet[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    packet[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    packet[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    packet[11] = static_cast<uint8_t>(ssrc & 0xFF);
    std::memcpy(packet.data() + 12, payload.data(), payload.size());
    return packet;
}

RtpPacketView ParseView(const std::vector<uint8_t>& packet) {
    RtpPacketView view;
    std::string error;
    const bool ok = ParseRtpPacketV1(packet.data(), packet.size(), view, &error);
    CHECK(ok);
    return view;
}

// Splitst een H.264 NAL in FU-A RTP-payloads (zonder 12-byte RTP-header).
std::vector<std::vector<uint8_t>> MakeH264FuPayloads(const std::vector<uint8_t>& nal, size_t maxFragmentData = 8) {
    std::vector<std::vector<uint8_t>> payloads;
    const uint8_t header = nal[0];
    const uint8_t indicator = static_cast<uint8_t>((header & 0xE0) | 28);
    const uint8_t type = static_cast<uint8_t>(header & 0x1F);
    const size_t dataSize = nal.size() - 1;
    size_t offset = 0;
    while (offset < dataSize) {
        const size_t chunk = std::min(maxFragmentData, dataSize - offset);
        const bool start = offset == 0;
        const bool end = offset + chunk >= dataSize;
        std::vector<uint8_t> payload;
        payload.push_back(indicator);
        payload.push_back(static_cast<uint8_t>((start ? 0x80 : 0) | (end ? 0x40 : 0) | type));
        payload.insert(payload.end(), nal.begin() + 1 + static_cast<ptrdiff_t>(offset),
                       nal.begin() + 1 + static_cast<ptrdiff_t>(offset + chunk));
        payloads.push_back(std::move(payload));
        offset += chunk;
    }
    return payloads;
}

// Splitst een HEVC NAL in FU-payloads (zonder 12-byte RTP-header).
std::vector<std::vector<uint8_t>> MakeHevcFuPayloads(const std::vector<uint8_t>& nal, size_t maxFragmentData = 8) {
    std::vector<std::vector<uint8_t>> payloads;
    const uint8_t type = static_cast<uint8_t>((nal[0] >> 1) & 0x3F);
    const uint8_t b0 = static_cast<uint8_t>((nal[0] & 0x81) | (49 << 1));
    const uint8_t b1 = nal[1];
    const size_t dataSize = nal.size() - 2;
    size_t offset = 0;
    while (offset < dataSize) {
        const size_t chunk = std::min(maxFragmentData, dataSize - offset);
        const bool start = offset == 0;
        const bool end = offset + chunk >= dataSize;
        std::vector<uint8_t> payload;
        payload.push_back(b0);
        payload.push_back(b1);
        payload.push_back(static_cast<uint8_t>((start ? 0x80 : 0) | (end ? 0x40 : 0) | type));
        payload.insert(payload.end(), nal.begin() + 2 + static_cast<ptrdiff_t>(offset),
                       nal.begin() + 2 + static_cast<ptrdiff_t>(offset + chunk));
        payloads.push_back(std::move(payload));
        offset += chunk;
    }
    return payloads;
}

bool Contains(const std::vector<uint8_t>& haystack, const std::vector<uint8_t>& needle) {
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) != haystack.end();
}

std::vector<uint8_t> WithStartCode(const std::vector<uint8_t>& nal) {
    std::vector<uint8_t> out = {0x00, 0x00, 0x00, 0x01};
    out.insert(out.end(), nal.begin(), nal.end());
    return out;
}

std::vector<uint8_t> Concat(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> out;
    for (const auto& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// ---------------------------------------------------------------------------
// JSON / control-framing
// ---------------------------------------------------------------------------

void TestJsonRoundTrip() {
    const std::string text = R"({"type":"hello","protocol":1,"name":"Windows laptop \"NL\" \\ test","ratio":12.5,"neg":-3,"flag":true,"none":null,"arr":[1,"twee",{"x":2.5}],"unicode":"\u00E9\u2603"})";
    std::string error;
    const auto parsed = Json::Parse(text, &error);
    CHECK(parsed.has_value());
    if (!parsed.has_value()) {
        std::printf("  parse error: %s\n", error.c_str());
        return;
    }
    CHECK(parsed->GetString("type") == "hello");
    CHECK_EQ(parsed->GetInt64("protocol"), 1);
    CHECK(parsed->GetString("name") == "Windows laptop \"NL\" \\ test");
    CHECK(std::fabs(parsed->GetNumber("ratio") - 12.5) < 1e-9);
    CHECK_EQ(parsed->GetInt64("neg"), -3);
    CHECK(parsed->GetBool("flag"));
    CHECK(parsed->Find("none") != nullptr && parsed->Find("none")->IsNull());
    const Json* arr = parsed->Find("arr");
    CHECK(arr != nullptr && arr->IsArray() && arr->Size() == 3);
    if (arr != nullptr && arr->Size() == 3) {
        CHECK(arr->AsArray()[0].IsNumber() && arr->AsArray()[0].AsNumber() == 1.0);
        CHECK_EQ(arr->AsArray()[0].GetInt64("x", -1), -1);  // getal is geen object: fallback
        CHECK(arr->AsArray()[1].AsString() == "twee");
        CHECK(arr->AsArray()[2].GetNumber("x") == 2.5);
    }
    const std::wstring uni = Utf8ToWide(parsed->GetString("unicode"));
    CHECK(uni == L"\u00E9\u2603");

    const std::string dumped = parsed->Dump();
    const auto reparsed = Json::Parse(dumped, &error);
    CHECK(reparsed.has_value());
    if (reparsed.has_value()) {
        CHECK(reparsed->GetString("name") == parsed->GetString("name"));
        CHECK(reparsed->GetString("unicode") == parsed->GetString("unicode"));
        CHECK(std::fabs(reparsed->GetNumber("ratio") - 12.5) < 1e-9);
    }
    CHECK(dumped.find("12.5") != std::string::npos);
    CHECK(dumped.find("true") != std::string::npos);
}

void TestJsonInvalid() {
    CHECK(!Json::Parse("").has_value());
    CHECK(!Json::Parse("{").has_value());
    CHECK(!Json::Parse("{\"a\":1} trailing").has_value());
    CHECK(!Json::Parse("{\"a\":01}").has_value());
    CHECK(!Json::Parse("{\"a\":\"\\x\"}").has_value());
    CHECK(!Json::Parse("{\"a\":\"line\nbreak\"}").has_value());
    CHECK(!Json::Parse("[1,2,]").has_value());
    CHECK(!Json::Parse("{\"a\":1,}").has_value());
    CHECK(!Json::Parse("\"\\uD800\"").has_value());
    CHECK(Json::Parse(" \r\n\t {\"a\" : [ true , false , null , -1.5e2 ] } \n").has_value());
}

void TestControlFraming() {
    const Json hello = ctl::MakeHello("Windows laptop", "11111111-2222-4333-8444-555555555555", 54321);
    const std::vector<uint8_t> frame = ctl::EncodeControlFrame(hello);
    CHECK(frame.size() > 4);
    const uint32_t length = (static_cast<uint32_t>(frame[0]) << 24) | (static_cast<uint32_t>(frame[1]) << 16) |
                            (static_cast<uint32_t>(frame[2]) << 8) | frame[3];
    CHECK_EQ(length, frame.size() - 4);

    ctl::ControlFrameParser parser;
    std::string out;
    CHECK(parser.Pop(out) == ctl::ControlFrameParser::Result::NeedMore);

    // Byte-voor-byte voeden: parser moet met willekeurige TCP-fragmentatie omgaan.
    bool gotFrame = false;
    for (size_t i = 0; i < frame.size(); ++i) {
        parser.Feed(&frame[i], 1);
        const auto result = parser.Pop(out);
        if (i + 1 < frame.size()) {
            CHECK(result == ctl::ControlFrameParser::Result::NeedMore);
        } else {
            CHECK(result == ctl::ControlFrameParser::Result::Frame);
            gotFrame = true;
        }
    }
    CHECK(gotFrame);
    const auto parsed = Json::Parse(out);
    CHECK(parsed.has_value() && parsed->GetString("type") == "hello");
    CHECK(parsed.has_value() && parsed->GetInt64("protocol") == 1);
    CHECK(parsed.has_value() && parsed->GetString("clientName") == "Windows laptop");
    CHECK(parsed.has_value() && parsed->GetInt64("udpPort") == 54321);
    CHECK_EQ(parser.Buffered(), 0u);
}

void TestControlFramingMultipleAndErrors() {
    const std::vector<uint8_t> f1 = ctl::EncodeControlFrame(std::string("{\"type\":\"heartbeat\",\"t\":123456}"));
    const std::vector<uint8_t> f2 = ctl::EncodeControlFrame(ctl::MakeStart(StreamConfig{1920, 1080, 60, VideoCodec::HEVC, 25000, 50000}));
    std::vector<uint8_t> combined = f1;
    combined.insert(combined.end(), f2.begin(), f2.end());
    combined.insert(combined.end(), f2.begin(), f2.end());

    ctl::ControlFrameParser parser;
    parser.Feed(combined.data(), combined.size());
    std::string out;
    CHECK(parser.Pop(out) == ctl::ControlFrameParser::Result::Frame);
    CHECK(out == "{\"type\":\"heartbeat\",\"t\":123456}");
    CHECK(parser.Pop(out) == ctl::ControlFrameParser::Result::Frame);
    const auto start1 = Json::Parse(out);
    CHECK(start1.has_value() && start1->GetString("type") == "start");
    CHECK(start1.has_value() && start1->GetString("codec") == "hevc");
    CHECK(start1.has_value() && start1->GetInt64("width") == 1920);
    CHECK(start1.has_value() && start1->GetInt64("maxBitrateKbps") == 50000);
    CHECK(parser.Pop(out) == ctl::ControlFrameParser::Result::Frame);
    CHECK(parser.Pop(out) == ctl::ControlFrameParser::Result::NeedMore);

    // Config heeft dezelfde velden als start, maar type=config.
    const Json cfg = ctl::MakeConfig(StreamConfig{1280, 720, 30, VideoCodec::H264, 3500, 8000});
    CHECK(cfg.GetString("type") == "config");
    CHECK_EQ(cfg.GetInt64("width"), 1280);
    CHECK_EQ(cfg.GetInt64("fps"), 30);
    CHECK(cfg.GetString("codec") == "h264");
    CHECK_EQ(cfg.GetInt64("bitrateKbps"), 3500);
    CHECK_EQ(cfg.GetInt64("maxBitrateKbps"), 8000);

    // Foutieve lengtes.
    ctl::ControlFrameParser bad;
    const uint8_t zero[4] = {0, 0, 0, 0};
    bad.Feed(zero, 4);
    std::string error;
    CHECK(bad.Pop(out, &error) == ctl::ControlFrameParser::Result::Error);
    CHECK(!error.empty());
    const uint8_t tooBig[4] = {0x7F, 0xFF, 0xFF, 0xFF};
    bad.Feed(tooBig, 4);
    CHECK(bad.Pop(out, &error) == ctl::ControlFrameParser::Result::Error);

    // Onbekende velden en ontbrekende velden mogen niet crashen.
    const auto unknown = Json::Parse("{\"type\":\"toekomst\",\"extra\":{\"x\":[1,2,3]},\"flag\":false}");
    CHECK(unknown.has_value());
    CHECK(unknown.has_value() && unknown->GetString("type") == "toekomst");
    CHECK(unknown.has_value() && unknown->GetString("bestaat_niet", "fallback") == "fallback");
    CHECK(unknown.has_value() && unknown->GetInt64("bestaat_niet", 42) == 42);
}

// ---------------------------------------------------------------------------
// RTP-parser
// ---------------------------------------------------------------------------

void TestParseRtp() {
    const std::vector<uint8_t> payload = {0x65, 0x88, 0x84, 0x21};
    const std::vector<uint8_t> packet = MakeRtp(96, true, 0x1234, 0x11223344, 0xAABBCCDD, payload);
    RtpPacketView view;
    std::string error;
    CHECK(ParseRtpPacketV1(packet.data(), packet.size(), view, &error));
    CHECK_EQ(view.payloadType, 96);
    CHECK(view.marker);
    CHECK_EQ(view.sequence, 0x1234);
    CHECK_EQ(view.timestamp, 0x11223344u);
    CHECK_EQ(view.ssrc, 0xAABBCCDDu);
    CHECK_EQ(view.payloadSize, payload.size());
    CHECK(std::memcmp(view.payload, payload.data(), payload.size()) == 0);

    std::vector<uint8_t> bad = packet;
    bad[0] = 0x81;  // CC != 0
    CHECK(!ParseRtpPacketV1(bad.data(), bad.size(), view, &error));
    bad[0] = 0x90;  // X bit
    CHECK(!ParseRtpPacketV1(bad.data(), bad.size(), view, &error));
    bad[0] = 0x80;
    CHECK(!ParseRtpPacketV1(bad.data(), 12, view, &error));
    CHECK(!ParseRtpPacketV1(bad.data(), 11, view, &error));
    CHECK(!ParseRtpPacketV1(nullptr, 0, view, &error));
}

// ---------------------------------------------------------------------------
// H.264 depacketizer
// ---------------------------------------------------------------------------

const std::vector<uint8_t> kH264Sps = {0x67, 0x42, 0x00, 0x1F, 0xAA, 0xBB, 0xCC};
const std::vector<uint8_t> kH264Pps = {0x68, 0xCE, 0x3C, 0x80};
const std::vector<uint8_t> kH264Idr = {0x65, 0x88, 0x84, 0x21, 0xA0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99};

void TestH264SingleNalAndParameterSets() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::H264);
    depack.SetStreamInfo(1280, 720, 60);
    (void)depack.ConsumeKeyframeRequest();  // reset vraagt om keyframe; voor deze test wissen

    uint16_t seq = 100;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(96, marker, seq++, ts, 0xCAFEBABE, payload);
        return depack.OnPacket(ParseView(pkt));
    };

    CHECK(!send(kH264Sps, false, 90000).has_value());
    CHECK(!send(kH264Pps, false, 90000).has_value());
    CHECK(depack.HasParameterSets());
    const uint32_t versionAfterPs = depack.ParamVersion();
    const auto frame = send(kH264Idr, true, 90000);
    CHECK(frame.has_value());
    if (frame.has_value()) {
        const std::vector<uint8_t> expected = Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps), WithStartCode(kH264Idr)});
        CHECK(frame->annexB == expected);
        CHECK(frame->paramSetsAnnexB == Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps)}));
        CHECK(frame->keyframe);
        CHECK_EQ(frame->width, 1280);
        CHECK_EQ(frame->height, 720);
        CHECK_EQ(frame->fps, 60);
        CHECK_EQ(frame->rtpTimestamp, 90000u);
        CHECK_EQ(frame->paramVersion, versionAfterPs);
        CHECK(frame->codec == VideoCodec::H264);
    }
    CHECK_EQ(metrics.corruptFramesDropped.load(), 0u);
    CHECK(!depack.ConsumeKeyframeRequest());

    // Delta-frame (type 1) zonder nieuwe parameter sets.
    const std::vector<uint8_t> delta = {0x41, 0x9A, 0x01, 0x02, 0x03, 0x04};
    const auto frame2 = send(delta, true, 93600);
    CHECK(frame2.has_value());
    if (frame2.has_value()) {
        CHECK(!frame2->keyframe);
        CHECK(frame2->annexB == WithStartCode(delta));
        CHECK(frame2->rtpTimestamp != 90000u);
        CHECK(frame2->paramSetsAnnexB == Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps)}));
    }
}

void TestH264FuA() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::H264);
    (void)depack.ConsumeKeyframeRequest();

    uint16_t seq = 1;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(96, marker, seq++, ts, 0x01020304, payload);
        return depack.OnPacket(ParseView(pkt));
    };
    CHECK(!send(kH264Sps, false, 1000).has_value());
    CHECK(!send(kH264Pps, false, 1000).has_value());

    std::vector<uint8_t> bigIdr = {0x65, 0x88};
    for (int i = 0; i < 137; ++i) {
        bigIdr.push_back(static_cast<uint8_t>((i * 37 + 11) & 0xFF));
    }
    const auto fuPayloads = MakeH264FuPayloads(bigIdr, 16);
    CHECK(fuPayloads.size() > 4);
    std::optional<DecodedFrame> frame;
    for (size_t i = 0; i < fuPayloads.size(); ++i) {
        const bool marker = i + 1 == fuPayloads.size();
        frame = send(fuPayloads[i], marker, 1000);
        if (!marker) {
            CHECK(!frame.has_value());
        }
    }
    CHECK(frame.has_value());
    if (frame.has_value()) {
        CHECK(frame->annexB == Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps), WithStartCode(bigIdr)}));
        CHECK(frame->keyframe);
    }
    CHECK_EQ(metrics.corruptFramesDropped.load(), 0u);

    // FU-A met start+end in hetzelfde packet (geldige randgeval).
    std::vector<uint8_t> tinyNal = {0x41, 0xAB, 0xCD};  // niet-IDR, type 1
    const auto singleFu = MakeH264FuPayloads(tinyNal, 100);
    CHECK_EQ(singleFu.size(), 1u);
    const auto frame2 = send(singleFu[0], true, 2000);
    CHECK(frame2.has_value());
    if (frame2.has_value()) {
        CHECK(!frame2->keyframe);
        CHECK(frame2->annexB == WithStartCode(tinyNal));
    }
}

void TestH264CorruptionAndRecovery() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::H264);
    (void)depack.ConsumeKeyframeRequest();
    uint16_t seq = 1;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(96, marker, seq++, ts, 0x55AA55AA, payload);
        return depack.OnPacket(ParseView(pkt));
    };

    CHECK(!send(kH264Sps, false, 100).has_value());
    CHECK(!send(kH264Pps, false, 100).has_value());
    std::vector<uint8_t> bigIdr = {0x65, 0x88, 0x01, 0x02, 0x03};
    for (int i = 0; i < 60; ++i) bigIdr.push_back(static_cast<uint8_t>(i + 20));
    auto pieces = MakeH264FuPayloads(bigIdr, 10);
    CHECK(pieces.size() >= 4);
    CHECK(!send(pieces[0], false, 100).has_value());
    depack.NotifyPacketLoss();  // seq-gap midden in de FU-A
    CHECK(depack.ConsumeKeyframeRequest());
    CHECK(!send(pieces[1], false, 100).has_value());
    CHECK(!send(pieces.back(), true, 100).has_value());  // marker: corrupte AU wordt opgeruimd
    CHECK_EQ(metrics.corruptFramesDropped.load(), 1u);
    CHECK(!depack.ConsumeKeyframeRequest());

    // Een losse FU-continuatie zonder start is ongeldig en vraagt opnieuw om keyframe.
    const std::vector<uint8_t> orphanFu = {0x7C, 0x05, 0x11, 0x22};  // FU-A, geen S/E, type 5
    CHECK(!send(orphanFu, true, 200).has_value());
    CHECK_EQ(metrics.corruptFramesDropped.load(), 2u);
    CHECK(depack.ConsumeKeyframeRequest());

    // Niet-ondersteund payloadtype (STAP-A = 24) -> corrupt + keyframe.
    const std::vector<uint8_t> stapA = {0x78, 0x00, 0x02, 0x41, 0xAA, 0x00, 0x02, 0x41, 0xBB};
    CHECK(!send(stapA, true, 300).has_value());
    CHECK_EQ(metrics.corruptFramesDropped.load(), 3u);

    // Timestampwissel zonder markerbit: onvolledige AU laten vallen.
    CHECK(!send({0x41, 0x01}, false, 400).has_value());
    CHECK(!send(kH264Sps, false, 500).has_value());  // nieuwe timestamp -> oude AU drop
    CHECK_EQ(metrics.corruptFramesDropped.load(), 4u);
    CHECK(!send(kH264Pps, false, 500).has_value());
    const auto good = send(kH264Idr, true, 500);
    CHECK(good.has_value());
    if (good.has_value()) {
        CHECK(good->keyframe);
        CHECK(good->decoderResetRequired);  // eerste keyframe na verlies: decoder resetten
        CHECK(good->annexB == Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps), WithStartCode(kH264Idr)}));
    }
    CHECK_EQ(metrics.corruptFramesDropped.load(), 4u);

    // Na het keyframe weer normale deltaframes; na nieuw verlies worden deltaframes weggegooid
    // tot het volgende keyframe en krijgt dat keyframe weer decoderResetRequired.
    const auto deltaA = send({0x41, 0xAA}, true, 600);
    CHECK(deltaA.has_value() && !deltaA->keyframe && !deltaA->decoderResetRequired);
    depack.NotifyPacketLoss();
    CHECK(depack.ConsumeKeyframeRequest());
    const auto deltaDiscarded = send({0x41, 0xBB}, true, 700);
    CHECK(!deltaDiscarded.has_value());
    CHECK_EQ(metrics.framesDiscardedPreKeyframe.load(), 1u);
    const auto recovered = send(kH264Idr, true, 800);
    CHECK(recovered.has_value());
    if (recovered.has_value()) {
        CHECK(recovered->keyframe);
        CHECK(recovered->decoderResetRequired);
    }
    const auto deltaB = send({0x41, 0xCC}, true, 900);
    CHECK(deltaB.has_value() && !deltaB->keyframe && !deltaB->decoderResetRequired);
    CHECK_EQ(metrics.framesDiscardedPreKeyframe.load(), 1u);
}

void TestH264BoundedAssembly() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::H264);
    (void)depack.ConsumeKeyframeRequest();
    std::vector<uint8_t> bigNal(1400, 0x11);
    bigNal[0] = 0x41;  // single NAL type 1, geen startcode-bytes
    // 4 MiB / 1400 ≈ 3000 packets; daarna moet de AU als corrupt gemarkeerd zijn.
    uint16_t seq = 1;
    uint32_t ts = 700;
    bool droppedAtMarker = false;
    for (int i = 0; i < 3100; ++i) {
        const auto pkt = MakeRtp(96, i == 3099, seq++, ts, 0x11112222, bigNal);
        const auto frame = depack.OnPacket(ParseView(pkt));
        if (frame.has_value()) {
            droppedAtMarker = true;
        }
    }
    CHECK(!droppedAtMarker);
    CHECK_EQ(metrics.corruptFramesDropped.load(), 1u);
    CHECK(depack.ConsumeKeyframeRequest());
    // Geen blijvende groei: de assembly is leeggemaakt en een nieuw keyframe werkt.
    const auto pkt = MakeRtp(96, true, seq++, ts + 3000, 0x11112222, kH264Idr);
    const auto recovered = depack.OnPacket(ParseView(pkt));
    CHECK(recovered.has_value());
    if (recovered.has_value()) {
        CHECK(recovered->annexB == WithStartCode(kH264Idr));
    }
}

// ---------------------------------------------------------------------------
// HEVC depacketizer
// ---------------------------------------------------------------------------

const std::vector<uint8_t> kHevcVps = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x01, 0x60};
const std::vector<uint8_t> kHevcSps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00};
const std::vector<uint8_t> kHevcPps = {0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40};
const std::vector<uint8_t> kHevcIdr = {0x26, 0x01, 0xAF, 0x08, 0x4D, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};

void TestHevcSingleAndParameterSets() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::HEVC);
    depack.SetStreamInfo(1920, 1080, 60);
    (void)depack.ConsumeKeyframeRequest();
    uint16_t seq = 1;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(97, marker, seq++, ts, 0x0BADF00D, payload);
        return depack.OnPacket(ParseView(pkt));
    };
    CHECK(!send(kHevcVps, false, 9000).has_value());
    CHECK(!send(kHevcSps, false, 9000).has_value());
    CHECK(!depack.HasParameterSets());
    CHECK(!send(kHevcPps, false, 9000).has_value());
    CHECK(depack.HasParameterSets());
    const auto frame = send(kHevcIdr, true, 9000);
    CHECK(frame.has_value());
    if (frame.has_value()) {
        CHECK(frame->keyframe);
        CHECK(frame->codec == VideoCodec::HEVC);
        CHECK_EQ(frame->width, 1920);
        CHECK_EQ(frame->height, 1080);
        CHECK(frame->annexB == Concat({WithStartCode(kHevcVps), WithStartCode(kHevcSps), WithStartCode(kHevcPps), WithStartCode(kHevcIdr)}));
        CHECK(frame->paramSetsAnnexB == Concat({WithStartCode(kHevcVps), WithStartCode(kHevcSps), WithStartCode(kHevcPps)}));
    }
    CHECK_EQ(metrics.corruptFramesDropped.load(), 0u);

    // CRA_NUT (type 21) is ook een IRAP/keyframe; TRAIL_R (type 1) niet.
    std::vector<uint8_t> cra = {0x2A, 0x01, 0x99, 0x88, 0x77};
    const auto f2 = send(cra, true, 12000);
    CHECK(f2.has_value());
    if (f2.has_value()) {
        CHECK(f2->keyframe);
        CHECK(f2->annexB == WithStartCode(cra));
    }
    std::vector<uint8_t> trail = {0x02, 0x01, 0xAA, 0xBB};
    const auto f3 = send(trail, true, 15000);
    CHECK(f3.has_value());
    if (f3.has_value()) {
        CHECK(!f3->keyframe);
    }
}

void TestHevcFu() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::HEVC);
    (void)depack.ConsumeKeyframeRequest();
    uint16_t seq = 10;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(97, marker, seq++, ts, 0x77778888, payload);
        return depack.OnPacket(ParseView(pkt));
    };

    // Parameter sets als FU (grote SPS) en single NAL.
    CHECK(!send(kHevcVps, false, 5000).has_value());
    std::vector<uint8_t> bigSps = {0x42, 0x01, 0x01, 0x01, 0x60};
    for (int i = 0; i < 90; ++i) bigSps.push_back(static_cast<uint8_t>(0x80 + (i % 60)));
    const auto spsFu = MakeHevcFuPayloads(bigSps, 10);
    CHECK(spsFu.size() > 3);
    for (size_t i = 0; i < spsFu.size(); ++i) {
        CHECK(!send(spsFu[i], false, 5000).has_value());
    }
    CHECK(!send(kHevcPps, false, 5000).has_value());
    CHECK(depack.HasParameterSets());

    std::vector<uint8_t> bigIrap = {0x26, 0x01, 0xAF};
    for (int i = 0; i < 211; ++i) {
        bigIrap.push_back(static_cast<uint8_t>((i * 13 + 7) & 0xFF));
    }
    const auto fu = MakeHevcFuPayloads(bigIrap, 17);
    CHECK(fu.size() > 4);
    std::optional<DecodedFrame> frame;
    for (size_t i = 0; i < fu.size(); ++i) {
        const bool marker = i + 1 == fu.size();
        frame = send(fu[i], marker, 5000);
        if (!marker) {
            CHECK(!frame.has_value());
        }
    }
    CHECK(frame.has_value());
    if (frame.has_value()) {
        CHECK(frame->keyframe);
        CHECK(frame->annexB == Concat({WithStartCode(kHevcVps), WithStartCode(bigSps), WithStartCode(kHevcPps), WithStartCode(bigIrap)}));
        CHECK(frame->paramSetsAnnexB == Concat({WithStartCode(kHevcVps), WithStartCode(bigSps), WithStartCode(kHevcPps)}));
    }
    CHECK_EQ(metrics.corruptFramesDropped.load(), 0u);

    // FU voor een niet-IRAP NAL (TRAIL_R, type 1) met timestampwissel halverwege -> drop.
    std::vector<uint8_t> trail = {0x02, 0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA};
    auto trailFu = MakeHevcFuPayloads(trail, 4);
    CHECK(trailFu.size() >= 2);
    CHECK(!send(trailFu[0], false, 8000).has_value());
    CHECK(!send(kHevcVps, false, 16000).has_value());  // nieuwe timestamp, oude AU onvolledig
    CHECK_EQ(metrics.corruptFramesDropped.load(), 1u);
    CHECK(depack.ConsumeKeyframeRequest());
}

void TestHevcCorruption() {
    Metrics metrics;
    RtpDepacketizer depack(metrics);
    depack.Reset(VideoCodec::HEVC);
    (void)depack.ConsumeKeyframeRequest();
    uint16_t seq = 1;
    const auto send = [&](const std::vector<uint8_t>& payload, bool marker, uint32_t ts) {
        const auto pkt = MakeRtp(97, marker, seq++, ts, 0x12345678, payload);
        return depack.OnPacket(ParseView(pkt));
    };
    CHECK(!send(kHevcVps, false, 10).has_value());
    CHECK(!send(kHevcSps, false, 10).has_value());
    CHECK(!send(kHevcPps, false, 10).has_value());
    const auto pieces = MakeHevcFuPayloads(kHevcIdr, 4);
    CHECK(pieces.size() >= 2);
    CHECK(!send(pieces[0], false, 10).has_value());
    depack.NotifyPacketLoss();
    CHECK(depack.ConsumeKeyframeRequest());
    CHECK(!send(pieces.back(), true, 10).has_value());
    CHECK_EQ(metrics.corruptFramesDropped.load(), 1u);

    // Ongeldig HEVC-payloadtype 48 (AP) -> corrupt.
    const std::vector<uint8_t> ap = {0x60, 0x01, 0x00, 0x02, 0x26, 0x01};
    CHECK(!send(ap, true, 20).has_value());
    CHECK_EQ(metrics.corruptFramesDropped.load(), 2u);

    // Herstel met een geldige single-NAL IRAP.
    const auto ok = send(kHevcIdr, true, 30);
    CHECK(ok.has_value());
    if (ok.has_value()) {
        CHECK(ok->keyframe);
    }
}

// ---------------------------------------------------------------------------
// RtpStats / FrameQueue / RtpSession
// ---------------------------------------------------------------------------

void TestRtpStatsSeqWrapAndLoss() {
    Metrics metrics;
    RtpStats stats(metrics);
    stats.ResetSession();
    stats.ResetStream(1000000);
    uint32_t gap = 0;
    CHECK(stats.OnPacket(65534, 1000, 100, 1000000, gap));
    CHECK_EQ(gap, 0u);
    CHECK(stats.OnPacket(65535, 1000, 100, 1100000, gap));
    CHECK_EQ(gap, 0u);
    CHECK(stats.OnPacket(0, 1000, 100, 1200000, gap));
    CHECK_EQ(gap, 0u);
    CHECK(stats.OnPacket(1, 1000, 100, 1300000, gap));
    CHECK_EQ(gap, 0u);
    CHECK_EQ(stats.LostTotal(), 0u);
    CHECK(!stats.OnPacket(1, 1000, 100, 1400000, gap));  // duplicaat
    CHECK(!stats.OnPacket(65535, 1000, 100, 1500000, gap));  // te laat/oud
    CHECK(stats.OnPacket(4, 3000, 100, 2000000, gap));  // seq 2 en 3 ontbreken
    CHECK_EQ(gap, 2u);
    CHECK_EQ(stats.LostTotal(), 2u);
    CHECK_EQ(stats.UniqueTotal(), 5u);
    stats.RecordCompletedFrame();
    stats.RecordCompletedFrame();
    stats.EndInterval(2100000);  // 1,1 s na ResetStream
    CHECK(std::fabs(metrics.lossPercent.load() - (2.0 * 100.0 / 7.0)) < 1e-6);
    CHECK(metrics.rtpPacketsLost.load() == 2u);
    CHECK(std::fabs(metrics.recvFps.load() - (2.0 / 1.1)) < 1e-6);
    CHECK(std::fabs(metrics.recvBitrateKbps.load() - (500.0 * 8.0 / 1100.0)) < 1e-6);
    CHECK(metrics.jitterMs.load() >= 0.0);

    // Nieuwe stream: statistieken beginnen opnieuw, zonder exception bij seq-reset.
    stats.ResetStream(3000000);
    CHECK(stats.OnPacket(120, 5000, 80, 3000000, gap));
    CHECK_EQ(gap, 0u);
    stats.EndInterval(3500000);
    CHECK_EQ(metrics.lossPercent.load(), 0.0);
}

void TestFrameQueueBounded() {
    Metrics metrics;
    FrameQueue queue(metrics, 3);
    for (int i = 0; i < 5; ++i) {
        DecodedFrame frame;
        frame.rtpTimestamp = static_cast<uint32_t>(i);
        frame.keyframe = (i == 0);
        const bool overflow = queue.Push(std::move(frame));
        CHECK_EQ(overflow, i >= 3);
    }
    CHECK_EQ(queue.Size(), 3u);
    CHECK_EQ(metrics.framesDropped.load(), 2u);
    DecodedFrame out;
    CHECK(queue.TryPop(out));
    CHECK_EQ(out.rtpTimestamp, 2u);  // oudste twee (0 en 1) zijn weggevallen
    CHECK(queue.TryPop(out));
    CHECK_EQ(out.rtpTimestamp, 3u);
    CHECK(queue.TryPop(out));
    CHECK_EQ(out.rtpTimestamp, 4u);
    CHECK(!queue.TryPop(out));
    queue.Clear();
    CHECK_EQ(queue.Size(), 0u);

    // Standaardcapaciteit voor de decoder-inputwachtrij is 2 access units.
    Metrics metrics2;
    FrameQueue bounded(metrics2);
    CHECK_EQ(bounded.Capacity(), 2u);
    for (int i = 0; i < 3; ++i) {
        DecodedFrame frame;
        frame.rtpTimestamp = static_cast<uint32_t>(100 + i);
        const bool overflow = bounded.Push(std::move(frame));
        CHECK_EQ(overflow, i == 2);
    }
    CHECK_EQ(bounded.Size(), 2u);
    CHECK_EQ(metrics2.framesDropped.load(), 1u);
    CHECK(bounded.TryPop(out));
    CHECK_EQ(out.rtpTimestamp, 101u);  // oudste (100) is bij overloop weggevallen
}

void TestRtpSessionEndToEnd() {
    Metrics metrics;
    FrameQueue queue(metrics, 3);
    RtpSession session(metrics, queue);
    const uint32_t ssrc = 0xA1B2C3D4;
    session.ResetSession();
    session.ResetStream(ssrc, VideoCodec::H264, 1280, 720, 60, 4000);
    CHECK(session.ConsumeKeyframeRequest());  // nieuwe stream vraagt keyframe

    int64_t arrival = NowUs();
    uint16_t seq = 1;
    const auto sendRaw = [&](const std::vector<uint8_t>& rtpPayload, bool marker, uint32_t ts, uint32_t useSsrc, uint8_t pt) {
        const auto packet = MakeRtp(pt, marker, seq++, ts, useSsrc, rtpPayload);
        session.OnDatagram(packet.data(), packet.size(), arrival);
        arrival += 1000;
    };

    // Verkeerde ssrc en verkeerde PT worden genegeerd.
    sendRaw(kH264Sps, false, 1000, ssrc + 1, 96);
    sendRaw(kH264Sps, false, 1000, ssrc, 97);
    CHECK_EQ(metrics.rtpInvalidPackets.load(), 2u);
    CHECK_EQ(metrics.rtpPacketsReceived.load(), 0u);

    sendRaw(kH264Sps, false, 1000, ssrc, 96);
    sendRaw(kH264Pps, false, 1000, ssrc, 96);
    sendRaw(kH264Idr, true, 1000, ssrc, 96);
    CHECK_EQ(metrics.rtpPacketsReceived.load(), 3u);
    CHECK_EQ(metrics.framesReceived.load(), 1u);
    CHECK_EQ(metrics.keyFramesReceived.load(), 1u);
    CHECK_EQ(metrics.rtpPacketsLost.load(), 0u);
    CHECK_EQ(metrics.framesDropped.load(), 0u);
    CHECK_EQ(metrics.corruptFramesDropped.load(), 0u);
    session.Tick(arrival);
    DecodedFrame frame;
    CHECK(queue.TryPop(frame));
    CHECK(frame.keyframe);
    CHECK_EQ(frame.width, 1280);
    CHECK_EQ(frame.height, 720);
    CHECK(frame.annexB == Concat({WithStartCode(kH264Sps), WithStartCode(kH264Pps), WithStartCode(kH264Idr)}));

    // Seq-gap midden in een frame: corrupte AU + keyframe-aanvraag.
    (void)session.ConsumeKeyframeRequest();
    sendRaw({0x41, 0x01, 0x02}, false, 2000, ssrc, 96);
    seq += 1;  // gesimuleerde packetloss
    sendRaw({0x41, 0x03}, true, 2000, ssrc, 96);
    // Het sluitpacket wacht kort in de reorderbuffer; na 3 ms wordt het gat als verlies vastgesteld.
    CHECK_EQ(metrics.rtpPacketsLost.load(), 0u);
    session.Tick(arrival + 4000);
    CHECK_EQ(metrics.corruptFramesDropped.load(), 1u);
    CHECK_EQ(metrics.rtpPacketsLost.load(), 1u);
    CHECK(metrics.framesReceived.load() == 1u);
    CHECK(session.ConsumeKeyframeRequest());
    CHECK(!queue.TryPop(frame));

    // Nieuwe ssrc via ResetStream: oude ssrc-packets worden genegeerd.
    const uint32_t ssrc2 = 0x0F0E0D0C;
    session.ResetStream(ssrc2, VideoCodec::HEVC, 1920, 1080, 60, 8000);
    CHECK(session.ConsumeKeyframeRequest());
    const auto oldPacket = MakeRtp(96, true, seq, 3000, ssrc, kH264Idr);
    session.OnDatagram(oldPacket.data(), oldPacket.size(), arrival);
    CHECK(metrics.rtpInvalidPackets.load() == 3u);
    uint16_t hevcSeq = 500;
    for (const auto* nal : {&kHevcVps, &kHevcSps, &kHevcPps, &kHevcIdr}) {
        const bool marker = (nal == &kHevcIdr);
        const auto packet = MakeRtp(97, marker, hevcSeq++, 9000, ssrc2, *nal);
        session.OnDatagram(packet.data(), packet.size(), arrival);
        arrival += 1000;
    }
    CHECK(queue.TryPop(frame));
    CHECK(frame.keyframe);
    CHECK(frame.codec == VideoCodec::HEVC);
    CHECK_EQ(frame.width, 1920);
    CHECK_EQ(frame.height, 1080);
    CHECK_EQ(metrics.framesReceived.load(), 2u);
    CHECK_EQ(metrics.rtpPacketsReceived.load(), 9u);  // 3 (eerste AU) + 2 (delta met gap) + 4 (HEVC)

    // --- Reorder-tolerantie: twee verwisselde packets (seq 505 vóór 504) blijven compleet. ---
    const auto sendHevc = [&](uint16_t s, bool marker, uint32_t ts, const std::vector<uint8_t>& payload, int64_t at) {
        const auto pkt = MakeRtp(97, marker, s, ts, ssrc2, payload);
        session.OnDatagram(pkt.data(), pkt.size(), at);
    };
    const std::vector<uint8_t> hevcSei = {0x4E, 0x01, 0xAA};
    const std::vector<uint8_t> hevcTrail1 = {0x02, 0x01, 0xEE};
    const std::vector<uint8_t> hevcTrail2 = {0x02, 0x01, 0xEF};
    const int64_t reorderT = arrival + 5000;
    CHECK_EQ(hevcSeq, 504);
    sendHevc(505, true, 10500, hevcTrail1, reorderT);           // toekomstig packet: 3 ms bufferen
    CHECK_EQ(metrics.framesReceived.load(), 2u);
    sendHevc(504, false, 10500, hevcSei, reorderT + 500);       // ontbrekende voorganger arriveert op tijd
    CHECK_EQ(metrics.rtpPacketsLost.load(), 0u);
    CHECK_EQ(metrics.rtpDuplicates.load(), 0u);
    CHECK_EQ(metrics.framesReceived.load(), 3u);
    CHECK_EQ(metrics.rtpPacketsReceived.load(), 11u);
    CHECK(queue.TryPop(frame));
    CHECK(!frame.keyframe);
    CHECK(!frame.decoderResetRequired);
    CHECK(frame.annexB == Concat({WithStartCode(hevcSei), WithStartCode(hevcTrail1)}));

    // --- Echt gat: seq 506 ontbreekt; 507 wacht 3 ms en wordt dan als verlies afgehandeld. ---
    (void)session.ConsumeKeyframeRequest();
    const int64_t gapT = reorderT + 1000;
    sendHevc(507, true, 12000, hevcTrail2, gapT);
    session.Tick(gapT + 500);   // nog binnen de 3 ms: nog geen verlies
    CHECK_EQ(metrics.rtpPacketsLost.load(), 0u);
    CHECK_EQ(metrics.framesDiscardedPreKeyframe.load(), 0u);
    session.Tick(gapT + 3500);  // > 3 ms: gat wordt verlies, deltaframe 507 wordt weggegooid
    CHECK_EQ(metrics.rtpPacketsLost.load(), 1u);
    CHECK_EQ(metrics.framesReceived.load(), 3u);
    CHECK_EQ(metrics.framesDiscardedPreKeyframe.load(), 1u);
    CHECK(session.ConsumeKeyframeRequest());
    CHECK(!queue.TryPop(frame));

    // --- Keyframe-herstel: nieuwe IDR wordt geaccepteerd met decoderResetRequired; daarna direct delta's. ---
    uint16_t recSeq = 508;
    int64_t recT = gapT + 4000;
    for (const auto* nal : {&kHevcVps, &kHevcSps, &kHevcPps, &kHevcIdr}) {
        sendHevc(recSeq++, nal == &kHevcIdr, 15000, *nal, recT);
        recT += 500;
    }
    CHECK_EQ(metrics.framesReceived.load(), 4u);
    CHECK(queue.TryPop(frame));
    CHECK(frame.keyframe);
    CHECK(frame.decoderResetRequired);
    CHECK(!session.ConsumeKeyframeRequest());
    sendHevc(512, true, 16500, hevcTrail2, recT + 1000);
    CHECK_EQ(metrics.framesReceived.load(), 5u);
    CHECK(queue.TryPop(frame));
    CHECK(!frame.keyframe);
    CHECK(!frame.decoderResetRequired);
    CHECK_EQ(metrics.framesDiscardedPreKeyframe.load(), 1u);
    CHECK_EQ(metrics.rtpPacketsLost.load(), 1u);
}

// ---------------------------------------------------------------------------
// Test-runner
// ---------------------------------------------------------------------------

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

}  // namespace

int main() {
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("WSAStartup mislukt\n");
        return 2;
    }
    const TestCase tests[] = {
        {"JsonRoundTrip", TestJsonRoundTrip},
        {"JsonInvalid", TestJsonInvalid},
        {"ControlFraming", TestControlFraming},
        {"ControlFramingMultipleAndErrors", TestControlFramingMultipleAndErrors},
        {"ParseRtp", TestParseRtp},
        {"H264SingleNalAndParameterSets", TestH264SingleNalAndParameterSets},
        {"H264FuA", TestH264FuA},
        {"H264CorruptionAndRecovery", TestH264CorruptionAndRecovery},
        {"H264BoundedAssembly", TestH264BoundedAssembly},
        {"HevcSingleAndParameterSets", TestHevcSingleAndParameterSets},
        {"HevcFu", TestHevcFu},
        {"HevcCorruption", TestHevcCorruption},
        {"RtpStatsSeqWrapAndLoss", TestRtpStatsSeqWrapAndLoss},
        {"FrameQueueBounded", TestFrameQueueBounded},
        {"RtpSessionEndToEnd", TestRtpSessionEndToEnd},
    };
    int failedTests = 0;
    for (const auto& test : tests) {
        g_currentTest = test.name;
        const int before = g_failures;
        std::printf("[ RUN  ] %s\n", test.name);
        test.fn();
        const bool ok = g_failures == before;
        std::printf("[ %s ] %s\n", ok ? " OK " : "FAIL", test.name);
        if (!ok) {
            ++failedTests;
        }
    }
    std::printf("\n%d checks, %d mislukte checks, %d/%zu tests geslaagd\n", g_checks, g_failures,
                static_cast<int>(sizeof(tests) / sizeof(tests[0])) - failedTests, sizeof(tests) / sizeof(tests[0]));
    WSACleanup();
    return failedTests == 0 ? 0 : 1;
}
