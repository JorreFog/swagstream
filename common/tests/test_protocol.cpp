#include "swag/protocol.h"
#include "test.h"

using namespace swag;

TEST(outer_header_roundtrip) {
    OuterHeader h;
    h.type = PacketType::Video;
    h.flags = 0x8001;
    h.session_id = 0xdeadbeef;
    h.seq = 0x01020304;
    h.send_ts = 0xfffffff0;
    uint8_t b[16];
    h.encode(b);
    CHECK(b[0] == 1 && b[1] == 0x20 && b[8] == 0x04);  // little-endian seq
    auto d = OuterHeader::decode(b, 16);
    REQUIRE(d);
    CHECK(d->type == PacketType::Video && d->flags == 0x8001 && d->session_id == 0xdeadbeef);
    CHECK(d->seq == 0x01020304 && d->send_ts == 0xfffffff0);
    CHECK(!OuterHeader::decode(b, 15));
}

TEST(video_header_roundtrip_and_validation) {
    VideoHeader h;
    h.frame_id = 77;
    h.stripe_id = 2;
    h.stripe_count = 4;
    h.block_id = 1;
    h.block_count = 2;
    h.shard_index = 10;
    h.k = 8;
    h.m = 3;
    h.config_id = 5;
    h.block_bytes = 9000;
    h.stripe_bytes = 20000;
    h.capture_ts = 123456;
    h.ref_delta = 1;
    h.vflags = vflags::kLastStripe;
    h.codec = Codec::Av1;
    uint8_t b[28];
    h.encode(b);
    auto d = VideoHeader::decode(b, 28);
    REQUIRE(d);
    CHECK(d->frame_id == 77 && d->stripe_id == 2 && d->k == 8 && d->m == 3 && d->shard_index == 10);
    CHECK(d->block_bytes == 9000 && d->stripe_bytes == 20000 && d->capture_ts == 123456);
    CHECK(d->codec == Codec::Av1 && d->vflags == vflags::kLastStripe && d->config_id == 5);
    b[8] = 11;  // shard index == k + m -> invalid
    CHECK(!VideoHeader::decode(b, 28));
}

TEST(control_payload_multi_message) {
    std::vector<uint8_t> payload;
    FrameAck a{100, 0xff, 5};
    append_control_msg(payload, MsgType::FrameAck, false, 0, a.encode());
    StreamConfig c;
    c.width = 2560;
    c.stripe_count = 4;
    c.stripe_x = {0, 640, 1280, 1920};
    append_control_msg(payload, MsgType::StreamConfig, true, 42, c.encode());
    std::vector<ControlMsg> msgs;
    REQUIRE(parse_control_payload(payload.data(), payload.size(), msgs));
    REQUIRE(msgs.size() == 2);
    CHECK(msgs[0].type == MsgType::FrameAck && !msgs[0].reliable());
    CHECK(FrameAck::decode(msgs[0].body).newest_valid == 100);
    CHECK(msgs[1].reliable() && msgs[1].msg_id == 42);
    auto c2 = StreamConfig::decode(msgs[1].body);
    CHECK(c2.width == 2560 && c2.stripe_count == 4 && c2.stripe_x[3] == 1920);
    payload.pop_back();
    msgs.clear();
    CHECK(!parse_control_payload(payload.data(), payload.size(), msgs));
}

TEST(append_only_extension_rule) {
    // An older receiver ignores trailing bytes; a newer receiver reads missing fields as 0.
    ClientCaps c;
    c.features = 0x55;
    c.want_fps_mhz = 144000;
    auto b = c.encode();
    b.push_back(0xAA);  // field from the future
    auto d = ClientCaps::decode(b);
    CHECK(d.features == 0x55 && d.want_fps_mhz == 144000);
    std::vector<uint8_t> shortb(b.begin(), b.begin() + 16);
    auto e = ClientCaps::decode(shortb);
    CHECK(e.display_w == 1920 && e.features == 0 && e.want_fps_mhz == 0);
}

TEST(audio_packet_redundancy) {
    AudioPacket a;
    a.audio_seq = 9;
    a.frames = {{1, 2, 3}, {4, 5}};
    auto b = a.encode();
    auto d = AudioPacket::decode(b.data(), b.size());
    REQUIRE(d);
    CHECK(d->audio_seq == 9 && d->frames.size() == 2 && d->frames[1].size() == 2 && d->frames[1][1] == 5);
}

TEST(discovery_roundtrip) {
    DiscoveryAnnounce a;
    a.media_port = 9900;
    a.host_id[0] = 7;
    a.paired = true;
    a.name = "host";
    auto b = a.encode();
    auto d = DiscoveryAnnounce::decode(b.data(), b.size());
    REQUIRE(d);
    CHECK(d->media_port == 9900 && d->host_id[0] == 7 && d->paired && d->name == "host");
    DiscoveryProbe p;
    auto pb = p.encode();
    CHECK(DiscoveryProbe::decode(pb.data(), pb.size()).has_value());
    CHECK(!DiscoveryAnnounce::decode(pb.data(), pb.size()).has_value());
}

TEST(display_luminance_roundtrip) {
    DisplayLuminance d;
    d.seq = 65535;
    d.sdr_white_nits = 61;
    d.peak_nits = 160;
    d.min_millinits = 5;
    d.brightness_1e4 = 4960;
    d.flags = 1;
    auto v = d.encode();
    CHECK(v.size() == 12);
    auto e = DisplayLuminance::decode(v);
    CHECK(e.seq == 65535 && e.sdr_white_nits == 61 && e.peak_nits == 160 && e.min_millinits == 5 &&
          e.brightness_1e4 == 4960 && e.flags == 1);
    // short (older/newer) bodies decode without reading past the end
    std::vector<uint8_t> shortb(v.begin(), v.begin() + 4);
    auto f = DisplayLuminance::decode(shortb);
    CHECK(f.seq == 65535 && f.sdr_white_nits == 61 && f.peak_nits == 0);
}

TEST(hdr_caps_config_metadata_roundtrip) {
    ClientCaps c;
    c.hdr = hdrbit::kHdr10 | hdrbit::kHlg;
    c.panel_max_nits = 420;
    c.panel_max_avg_nits = 210;
    c.panel_min_millinits = 323;
    c.panel_primaries = kPrimariesP3D65;
    c.hdr_pref = HdrPref::Off;
    auto d = ClientCaps::decode(c.encode());
    CHECK(d.hdr == 3 && d.panel_max_nits == 420 && d.panel_max_avg_nits == 210 && d.panel_min_millinits == 323);
    CHECK(d.panel_primaries == kPrimariesP3D65 && d.hdr_pref == HdrPref::Off);
    // A pre-HDR client (caps end at want_fps_mhz, 40 B) decodes as "no HDR, pref auto".
    auto b = c.encode();
    b.resize(40);
    auto old = ClientCaps::decode(b);
    CHECK(old.hdr == 3 && old.panel_max_avg_nits == 0 && old.hdr_pref == HdrPref::Auto && old.panel_primaries[0] == 0);
    // HDR display target at offset 60; a client from before it (60 B) decodes as 0 = unknown.
    c.hdr_sdr_white_pq_nits = 128;
    c.hdr_peak_pq_nits = 4000;
    auto t = c.encode();
    CHECK(t.size() == 64 && t[60] == 128 && t[61] == 0);
    auto dt = ClientCaps::decode(t);
    CHECK(dt.hdr_sdr_white_pq_nits == 128 && dt.hdr_peak_pq_nits == 4000 && dt.panel_primaries == kPrimariesP3D65);
    t.resize(60);
    auto t60 = ClientCaps::decode(t);
    CHECK(t60.hdr_sdr_white_pq_nits == 0 && t60.hdr_peak_pq_nits == 0 && t60.panel_primaries == kPrimariesP3D65);

    MasteringDisplay md;
    md.prim = kPrimariesBt2020;
    md.max_lum = 4200000;
    md.min_lum = 3230;
    auto packed = md.pack();
    // SEI order: G first
    CHECK(ld16(&packed[0]) == kPrimariesBt2020[2] && ld16(&packed[8]) == kPrimariesBt2020[0]);
    auto mu = MasteringDisplay::unpack(packed);
    CHECK(mu.prim == kPrimariesBt2020 && mu.max_lum == 4200000 && mu.min_lum == 3230);

    StreamConfig s;
    s.dynamic_range = DynamicRange::Hdr10Pq;
    s.colour_primaries = 9;
    s.transfer = 16;
    s.matrix = 9;
    s.mastering = packed;
    s.max_cll = 420;
    s.max_fall = 210;
    s.tonemap_max_nits = 420;
    s.tonemap_avg_nits = 210;
    s.tonemap_min_millinits = 323;
    auto sd = StreamConfig::decode(s.encode());
    CHECK(sd.hdr() && sd.transfer == 16 && sd.colour_primaries == 9 && sd.matrix == 9 && sd.mastering == packed);
    CHECK(sd.max_cll == 420 && sd.max_fall == 210 && sd.tonemap_max_nits == 420 && sd.tonemap_min_millinits == 323);

    HdrMetadataMsg m;
    m.config_id = 3;
    m.from_frame = 12345;
    m.mastering = packed;
    m.max_cll = 400;
    m.max_fall = 100;
    auto md2 = HdrMetadataMsg::decode(m.encode());
    CHECK(md2.config_id == 3 && md2.from_frame == 12345 && md2.mastering == packed && md2.max_cll == 400 &&
          md2.max_fall == 100);
}
