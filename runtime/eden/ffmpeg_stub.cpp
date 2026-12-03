// SPDX-License-Identifier: GPL-3.0-or-later
//
// Replacement for Eden's video_core/host1x/ffmpeg.cpp: no FFmpeg libraries are linked
// (only its headers are used for the types in ffmpeg.h). Hardware video decoding
// (NVDEC, used for cutscenes) reports "codec unavailable" until a real decoder is added.

#include "video_core/host1x/ffmpeg.h"

namespace FFmpeg {

Packet::Packet(std::span<const u8> data) { (void)data; }
Packet::~Packet() = default;

Frame::Frame() = default;
Frame::~Frame() = default;

Decoder::Decoder(Tegra::Host1x::NvdecCommon::VideoCodec codec) { (void)codec; }

bool Decoder::SupportsDecodingOnDevice(AVPixelFormat* out_pix_fmt, AVHWDeviceType type) const {
    (void)out_pix_fmt;
    (void)type;
    return false;
}

std::vector<AVHWDeviceType> HardwareContext::GetSupportedDeviceTypes() { return {}; }
HardwareContext::~HardwareContext() = default;
bool HardwareContext::InitializeForDecoder(DecoderContext& decoder_context, const Decoder& decoder) {
    (void)decoder_context;
    (void)decoder;
    return false;
}
bool HardwareContext::InitializeWithType(AVHWDeviceType type) {
    (void)type;
    return false;
}

DecoderContext::DecoderContext(const Decoder& decoder) : m_decoder{decoder} {}
DecoderContext::~DecoderContext() = default;
void DecoderContext::InitializeHardwareDecoder(const HardwareContext& context, AVPixelFormat hw_pix_fmt) {
    (void)context;
    (void)hw_pix_fmt;
}
bool DecoderContext::OpenContext(const Decoder& decoder, std::span<const u8> extradata) {
    (void)decoder;
    (void)extradata;
    return false;
}
bool DecoderContext::SendPacket(const Packet& packet) {
    (void)packet;
    return false;
}
std::shared_ptr<Frame> DecoderContext::ReceiveFrame() { return {}; }

bool DecodeApi::Initialize(Tegra::Host1x::NvdecCommon::VideoCodec codec) {
    (void)codec;
    return false;
}
void DecodeApi::Reset() {}
bool DecodeApi::SendPacket(std::span<const u8> packet_data, const FrameOffsets& offsets,
                           std::optional<FrameDimensions> dimensions) {
    (void)packet_data;
    (void)offsets;
    (void)dimensions;
    return false;
}
std::optional<DecodeApi::DecodedFrame> DecodeApi::ReceiveFrame() { return std::nullopt; }

}  // namespace FFmpeg
