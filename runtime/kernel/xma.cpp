// XMA hardware decoder emulation (FFmpeg xma2 decoder).
//
// XMA_CONTEXT_DATA (64 bytes in physical memory, big-endian dwords, bitfields from the LSB;
// layout as documented by Xenia):
//   d0: input_buffer_0_packet_count:12 | loop_count:8 | input_buffer_0_valid:1 (b20) |
//       input_buffer_1_valid:1 (b21) | output_buffer_block_count:5 (b22) | output_buffer_write_offset:5 (b27)
//   d1: input_buffer_1_packet_count:12 | loop_subframe_*:8 | subframe_decode_count:4 | subframe_skip_count:3 |
//       sample_rate:2 (b27) | is_stereo:1 (b29) | unk:1 | output_buffer_valid:1 (b31)
//   d2: input_buffer_read_offset:26 (bits into the current input buffer) | error bits
//   d4: loop_end:26 | packet_metadata:5 | current_buffer:1 (b31)
//   d5/d6: input buffer 0/1 (physical), d7: output buffer (physical), d9: output_buffer_read_offset:5
// Input buffers hold 2048-byte XMA packets; the output is a ring of 256-byte blocks of
// big-endian 16-bit PCM (interleaved when stereo), consumed by the title's XAudio2.
#include "../common.h"
#include "../memory.h"
#include "../gpu/pause_menu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <unordered_map>
#include <vector>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

#pragma comment(lib, "avcodec.lib")
#pragma comment(lib, "avutil.lib")

namespace rt
{
    namespace
    {
        std::atomic<uint64_t> s_totalPackets{ 0 };
        constexpr uint32_t kPacketBytes = 2048;
        constexpr uint32_t kPacketBits = kPacketBytes * 8;
        constexpr uint32_t kPacketHeaderBits = 32;
        constexpr uint32_t kBlockBytes = 256;

        struct XmaDecoder
        {
            AVCodecContext* codec = nullptr;
            AVPacket* packet = nullptr;
            AVFrame* frame = nullptr;
            int channels = 0, sampleRate = 0;
            std::deque<int16_t> pending;   // decoded interleaved samples not yet written out
            uint64_t packetsDecoded = 0;
            uint64_t samplesDecoded = 0;
            uint64_t streamFrames = 0;       // frames in input consumed since the last drain
            uint64_t streamStartSamples = 0; // samplesDecoded at the last drain
            float peak = 0.0f;               // diagnostics: loudest sample since the last drain
            // Diagnostics: time the decoder ran out of input (inputSince) or of requests from the
            // title (requestSince, mid-stream only), logged when the gap is long enough to be heard.
            std::chrono::steady_clock::time_point inputSince{}, lastRequest{};
            bool waitingInput = false, midStream = false;
            bool fullChunk = false; // last drained buffer was a full 128 KB streaming read (64 packets): more follows
            bool fresh = true;      // next packet starts a new stream (decoder opened or flushed)
            uint64_t primed = 0;    // silence put before this stream (see s_streamPrime)

            ~XmaDecoder() { Close(); }

            void Close()
            {
                if (codec) avcodec_free_context(&codec);
                if (packet) av_packet_free(&packet);
                if (frame) av_frame_free(&frame);
                pending.clear();
            }

            bool Open(int ch, int rate)
            {
                Close();
                fresh = true;
                const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_XMA2);
                if (!dec)
                {
                    LOGE("FFmpeg has no XMA2 decoder");
                    return false;
                }
                codec = avcodec_alloc_context3(dec);
                codec->sample_rate = rate;
                av_channel_layout_default(&codec->ch_layout, ch);
                codec->block_align = kPacketBytes;
                // XMA2WAVEFORMATEX extension (little-endian): NumStreams, ChannelMask, ...
                codec->extradata = static_cast<uint8_t*>(av_mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE));
                codec->extradata_size = 34;
                codec->extradata[0] = 1; // one stream per hardware context
                uint32_t mask = ch == 2 ? 3 : 4;
                memcpy(codec->extradata + 2, &mask, 4);
                if (avcodec_open2(codec, dec, nullptr) < 0)
                {
                    LOGE("avcodec_open2(xma2, %d ch, %d Hz) failed", ch, rate);
                    Close();
                    return false;
                }
                packet = av_packet_alloc();
                frame = av_frame_alloc();
                LOGT("XMA decoder open: %d ch, %d Hz", ch, rate);
                channels = ch;
                sampleRate = rate;
                return true;
            }

            // End of the queued input: XMA2 streaming blocks are self-contained, so flush the
            // decoder to emit the frame it is still holding (it would otherwise wait for the
            // next packet, and the title only submits more data after this buffer completes).
            void Drain()
            {
                if (!codec)
                    return;
                if (avcodec_send_packet(codec, nullptr) == 0)
                    ReceiveFrames();
                avcodec_flush_buffers(codec);
            }

            void ReceiveFrames()
            {
                while (avcodec_receive_frame(codec, frame) == 0)
                {
                    int n = frame->nb_samples;
                    samplesDecoded += n;
                    for (int i = 0; i < n; i++)
                    {
                        for (int c = 0; c < channels; c++)
                        {
                            const float* src = reinterpret_cast<const float*>(frame->extended_data[std::min(c, frame->ch_layout.nb_channels - 1)]);
                            float v = src[i];
                            v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
                            peak = std::max(peak, std::fabs(v));
                            pending.push_back(int16_t(v * 32767.0f));
                        }
                    }
                    av_frame_unref(frame);
                }
            }

            void DecodePacket(const uint8_t* data)
            {
                if (av_new_packet(packet, kPacketBytes) < 0)
                    return;
                memcpy(packet->data, data, kPacketBytes);
                if (avcodec_send_packet(codec, packet) < 0)
                {
                    av_packet_unref(packet);
                    return;
                }
                av_packet_unref(packet);
                packetsDecoded++;
                s_totalPackets++;
                ReceiveFrames();
            }
        };

        std::unordered_map<uint32_t, XmaDecoder> s_decoders;
        // Streamed sounds (music/ambience, 128 KB reads) keep one decoder across chunks; FFmpeg's
        // trimmed encoder delay + held-back frames leave a constant deficit against the hardware
        // sample count (measured 4672 frames, stereo 44.1/48 kHz). Paying it as silence before the
        // stream starts avoids a ~100 ms gap at the end of the first chunk. Learned per channel
        // count if the measured deficit differs.
        uint64_t s_streamPrime[3] = { 0, 4672, 4672 };

        uint8_t* Phys(uint32_t addr) { return g_base + 0xA0000000u + (addr & (kPhysicalSize - 1)); }
    }

    uint64_t XmaPacketsDecoded() { return s_totalPackets.load(); }

    void XmaReleaseContext(uint32_t context)
    {
        s_decoders.erase(context);
    }

    // CONTEXT_CLEAR register: reset the context as the hardware does.
    void XmaClearContext(uint32_t c)
    {
        s_decoders.erase(c);
        w32(c, r32(c) & ~((1u << 20) | (1u << 21) | (0x1Fu << 27))); // inputs invalid, write offset 0
        w32(c + 4, r32(c + 4) & ~(1u << 31));                         // output invalid
        w32(c + 8, (r32(c + 8) & ~0x03FFFFFFu) | kPacketHeaderBits);  // read offset
        w32(c + 16, r32(c + 16) & ~(1u << 31));                       // current buffer 0
        w32(c + 36, r32(c + 36) & ~0x1Fu);                            // output read offset 0
    }

    // Advances one hardware context: decode input packets into the output ring while there is
    // room. Called periodically from the XMA thread.
    void XmaProcessContext(uint32_t c)
    {
        uint32_t d0 = r32(c), d1 = r32(c + 4), d2 = r32(c + 8), d4 = r32(c + 16);
        if (!(d1 >> 31)) // output_buffer_valid
            return;

        static const int kRates[4] = { 24000, 32000, 44100, 48000 };
        int channels = ((d1 >> 29) & 1) ? 2 : 1;
        int rate = kRates[(d1 >> 27) & 3];
        XmaDecoder& dec = s_decoders[c];
        if (dec.channels != channels || dec.sampleRate != rate || !dec.codec)
            if (!dec.Open(channels, rate))
                return;
        auto now = std::chrono::steady_clock::now();
        if (dec.midStream && dec.lastRequest.time_since_epoch().count())
        {
            double ms = std::chrono::duration<double, std::milli>(now - dec.lastRequest).count();
            if (ms > 250 && !gpu::menu::OpenWithin(ms + 100)) // the pause menu stops the game
                LOGW("[xma] ctx %08X: no decode request for %.0f ms mid-stream (%d ch %d Hz)", c, ms, channels, rate);
        }
        dec.lastRequest = now;

        uint32_t blocks = (d0 >> 22) & 0x1F;
        uint32_t out = r32(c + 28);
        if (!blocks || !out)
            return;
        uint32_t writeOff = (d0 >> 27) & 0x1F;
        const uint32_t samplesPerBlock = kBlockBytes / 2; // int16 values per block (all channels)

        // Hardware ring semantics: at the start of a request (output_buffer_valid set) read ==
        // write means empty; the decoder fills the ring completely, and when it stops with
        // write == read (full, or nothing decodable) it clears output_buffer_valid. The title's
        // XAudio2 waits for that before consuming the decoded blocks.
        uint32_t readOff = r32(c + 36) & 0x1F;
        uint32_t free = writeOff == readOff ? blocks : (readOff + blocks - writeOff) % blocks;

        bool changed = false;
        uint32_t consumedMask = 0;
        for (int guard = 0; guard < 256; guard++)
        {
            if (dec.pending.size() >= samplesPerBlock)
            {
                if (free == 0)
                    break;
                free--;
                uint8_t* dst = Phys(out + writeOff * kBlockBytes);
                for (uint32_t i = 0; i < samplesPerBlock; i++)
                {
                    uint16_t s = uint16_t(dec.pending.front());
                    dec.pending.pop_front();
                    dst[i * 2] = uint8_t(s >> 8);
                    dst[i * 2 + 1] = uint8_t(s);
                }
                writeOff = (writeOff + 1) % blocks;
                changed = true;
                continue;
            }

            // Need more decoded audio: take the next packet of the current input buffer.
            uint32_t cur = (d4 >> 31) & 1;
            if (!((d0 >> (20 + cur)) & 1))
            {
                uint32_t other = cur ^ 1;
                if (!((d0 >> (20 + other)) & 1))
                {
                    if (!dec.waitingInput)
                    {
                        dec.waitingInput = true;
                        dec.inputSince = now;
                    }
                    break; // no input
                }
                cur = other;
                d4 = (d4 & ~(1u << 31)) | (cur << 31);
                d2 = (d2 & ~0x03FFFFFFu) | kPacketHeaderBits;
                changed = true;
            }
            uint32_t packetCount = cur == 0 ? (d0 & 0xFFF) : (d1 & 0xFFF);
            uint32_t buffer = r32(c + (cur == 0 ? 20 : 24));
            uint32_t packetIndex = (d2 & 0x03FFFFFF) / kPacketBits;
            if (packetIndex >= packetCount || !buffer)
            {
                // input buffer consumed: hand it back to the title and switch buffers.
                // Count the frames it holds (packet header: frame_count:6 | frame_offset:15 |
                // metadata:3 | skip:8): the hardware outputs exactly 512 samples per frame, and
                // the title's XAudio2 completes the buffer only once it got all of them.
                uint64_t framesBefore = dec.streamFrames;
                if (buffer)
                    for (uint32_t p = 0; p < packetCount; p++)
                        dec.streamFrames += r32(0xA0000000u + (buffer & (kPhysicalSize - 1)) + p * kPacketBytes) >> 26;
                d0 &= ~(1u << (20 + cur));
                consumedMask |= 1u << (20 + cur);
                d4 ^= (1u << 31);
                d2 = (d2 & ~0x03FFFFFFu) | kPacketHeaderBits;
                if (!((d0 >> (20 + (cur ^ 1))) & 1))
                {
                    // Nothing queued after this buffer. Pad with silence up to the hardware sample
                    // count (the title's XAudio2 completes the buffer, and queues the next one, only
                    // once it got them all; FFmpeg trims the encoder delay and holds back the last
                    // frame, the hardware does neither).
                    // A full 128 KB streaming read (64 packets) means the stream goes on in the next
                    // buffer: keep the decoder state and count samples from the stream start, so the
                    // deficit is paid once (end of the 1st chunk) and later chunks join seamlessly.
                    // Flushing here cost ~384 samples of silence plus a decoder reset at every chunk
                    // (a tick every ~5 s in the music). Shorter buffers end the sound: flush.
                    bool continues = packetCount == 64;
                    if (!continues)
                        dec.Drain();
                    uint64_t expected = dec.streamFrames * 512;
                    uint64_t got = dec.samplesDecoded - dec.streamStartSamples;
                    if (got < expected)
                    {
                        dec.pending.insert(dec.pending.end(), size_t(expected - got) * dec.channels, int16_t(0));
                        dec.samplesDecoded += expected - got;
                        if (continues && dec.primed && framesBefore == 0)
                            s_streamPrime[std::min(dec.channels, 2)] = dec.primed + (expected - got); // learn
                    }
                    LOGT("XMA ctx %08X end of queued input: %d ch %d Hz, %llu frames, %llu samples (padded %lld)%s, peak %.3f", c,
                         dec.channels, dec.sampleRate, dec.streamFrames, expected, int64_t(expected) - int64_t(got),
                         continues ? " [stream continues]" : "", dec.peak);
                    dec.peak = 0.0f;
                    dec.midStream = false;
                    dec.fullChunk = continues;
                    if (!continues)
                    {
                        dec.fresh = true;
                        dec.streamFrames = 0;
                        dec.streamStartSamples = dec.samplesDecoded;
                    }
                }
                changed = true;
                continue;
            }
            if (dec.waitingInput)
            {
                dec.waitingInput = false;
                double ms = std::chrono::duration<double, std::milli>(now - dec.inputSince).count();
                if (ms > 250 && dec.fullChunk)
                    LOGW("[xma] ctx %08X: input arrived %.0f ms after the decoder ran dry (%d ch %d Hz)", c, ms, channels, rate);
            }
            if (dec.fresh)
            {
                dec.fresh = false;
                dec.primed = 0;
                if (packetCount == 64)
                {
                    dec.primed = s_streamPrime[std::min(dec.channels, 2)];
                    dec.pending.insert(dec.pending.end(), size_t(dec.primed) * dec.channels, int16_t(0));
                    dec.samplesDecoded += dec.primed;
                }
            }
            dec.midStream = true;
            dec.DecodePacket(Phys(buffer + packetIndex * kPacketBytes));
            d2 = (d2 & ~0x03FFFFFFu) | ((packetIndex + 1) * kPacketBits + kPacketHeaderBits);
            changed = true;
        }

        if (writeOff == readOff)
        {
            w32(c + 4, r32(c + 4) & ~(1u << 31)); // output_buffer_valid = 0
            changed = true;
        }

        if (changed)
        {
            // Only touch the fields the decoder owns: write offset, and clear the valid bits of
            // buffers consumed in this pass (the title may have validated others meanwhile).
            uint32_t cur0 = r32(c);
            w32(c, (cur0 & ~(0x1Fu << 27) & ~consumedMask) | (writeOff << 27));
            w32(c + 8, (r32(c + 8) & ~0x03FFFFFFu) | (d2 & 0x03FFFFFF));
            w32(c + 16, (r32(c + 16) & ~(1u << 31)) | (d4 & (1u << 31)));
        }
    }
}
