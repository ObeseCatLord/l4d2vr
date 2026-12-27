// Opus voice chat, std-only parts: wire format, settings, VAD, transmit
// gating, jitter buffer with FEC/PLC decisions, negotiation, spatial gains,
// AGC and the server relay (vr_opus_voice.h, server_core/vr_server_voice.h).
#include "../L4D2VR/vr_opus_voice.h"
#include "../L4D2VR/server_core/vr_server_voice.h"
#include "../L4D2VR/server_core/vr_net_channel.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

static int g_Checks = 0;
static void CheckImpl(bool result, int line, const char* what)
{
    ++g_Checks;
    if (!result) { std::fprintf(stderr, "Check failed at line %d: %s\n", line, what); std::abort(); }
}
#define Check(result) CheckImpl((result), __LINE__, #result)

using namespace l4d2vr_voice;

static Frame MakeFrame(std::uint16_t seq, std::uint8_t spurt, std::uint8_t flags, int size, std::uint8_t fill = 0x5Au)
{
    Frame f;
    f.sequence = seq;
    f.talkspurt = spurt;
    f.flags = flags;
    f.size = static_cast<std::uint8_t>(size);
    for (int i = 0; i < size; ++i) f.data[i] = static_cast<std::uint8_t>(fill + i * 7);
    return f;
}

static void TestBase64()
{
    std::uint32_t rng = 12345u;
    for (int len = 0; len <= kMaxFrameBytes; ++len)
    {
        std::uint8_t in[kMaxFrameBytes], out[kMaxFrameBytes];
        for (int i = 0; i < len; ++i) { rng = rng * 1664525u + 1013904223u; in[i] = static_cast<std::uint8_t>(rng >> 24); }
        char text[kMaxFrameTextChars + 4] = {};
        const int chars = Base64Encode(in, len, text, sizeof(text));
        Check(chars == (len * 4 + 2) / 3);
        for (int i = 0; i < chars; ++i) Check(Base64Value(text[i]) >= 0);
        Check(Base64Decode(text, out, sizeof(out)) == len);
        Check(std::memcmp(in, out, static_cast<std::size_t>(len)) == 0);
    }
    std::uint8_t out[8];
    char small[4];
    const std::uint8_t three[3] = { 1, 2, 3 };
    Check(Base64Encode(three, 3, small, sizeof(small)) == -1);   // needs 5 bytes with the NUL
    Check(Base64Decode("A", out, 8) == -1);                       // impossible length
    Check(Base64Decode("AB+/", out, 8) == -1);                    // standard base64 characters are rejected
    Check(Base64Decode("AB==", out, 8) == -1);                    // no padding
    Check(Base64Decode("AB", out, 8) == -1);                      // non-canonical (low bits set)
    Check(Base64Decode("AA", out, 8) == 1 && out[0] == 0);
    Check(Base64Decode("AAAAAAAAAAAA", out, 8) == -1);           // overflow
}

static void TestFrames()
{
    for (int size = 1; size <= kMaxOpusBytes; size += 13)
    {
        const Frame f = MakeFrame(static_cast<std::uint16_t>(65530 + size), 7, size == 1 ? kFlagStart : 0, size);
        char text[kMaxFrameTextChars + 1] = {};
        Check(EncodeFrameText(f, text, sizeof(text)));
        Check(std::strlen(text) <= static_cast<std::size_t>(kMaxFrameTextChars));
        Frame g;
        Check(DecodeFrameText(text, g));
        Check(g.sequence == f.sequence && g.talkspurt == 7 && g.flags == f.flags && g.size == f.size);
        Check(std::memcmp(g.data, f.data, f.size) == 0);
        // The whole client command fits the engine's ServerCmd buffer ("cmd " + text < 255).
        const std::string command = std::string(kUpCommand) + " " + text;
        Check(command.size() + 4 < 255);
    }
    {
        const Frame full = MakeFrame(1, 1, 0, kMaxOpusBytes);
        char text[kMaxFrameTextChars + 1] = {};
        Check(EncodeFrameText(full, text, sizeof(text)));
        Check(std::strlen(text) == static_cast<std::size_t>(kMaxFrameTextChars));
        Check(std::string(kUpCommand).size() + 1 + std::strlen(text) + 4 < 255);
    }
    // End frames may be empty; nothing else may.
    Frame end = MakeFrame(9, 2, kFlagEnd, 0);
    char text[64];
    Check(EncodeFrameText(end, text, sizeof(text)));
    Frame g;
    Check(DecodeFrameText(text, g) && g.size == 0 && (g.flags & kFlagEnd));
    Frame empty = MakeFrame(9, 2, 0, 0);
    Check(!EncodeFrameText(empty, text, sizeof(text)));
    Frame badFlags = MakeFrame(9, 2, 0x80, 4);
    Check(!EncodeFrameText(badFlags, text, sizeof(text)));
    // Tampered bytes: wrong version, length mismatch, oversize.
    std::uint8_t bytes[kMaxFrameBytes + 8];
    const Frame f = MakeFrame(3, 1, 0, 10);
    const int n = SerializeFrame(f, bytes, sizeof(bytes));
    Check(n == kHeaderBytes + 10);
    Check(ParseFrameBytes(bytes, n, g));
    Check(!ParseFrameBytes(bytes, n - 1, g));
    bytes[0] = 2; Check(!ParseFrameBytes(bytes, n, g)); bytes[0] = 1;
    bytes[5] = kMaxOpusBytes + 1; Check(!ParseFrameBytes(bytes, kHeaderBytes + kMaxOpusBytes + 1, g));
    Check(!DecodeFrameText("not base64!", g));
    std::string tooLong(kMaxFrameTextChars + 4, 'A');
    Check(!DecodeFrameText(tooLong.c_str(), g));
    Check(SequenceDelta(2, 65534) == 4 && SequenceDelta(65534, 2) == -4);
    // Peers command.
    char line[64];
    Check(FormatPeers(PlayerBit(1) | PlayerBit(33) | PlayerBit(64), line, sizeof(line)));
    Check(std::string(line) == "l4d2vr_voice_peers 1 80000001\n");
    std::uint32_t v = 0;
    Check(ParseHex32("80000001", v) && v == 0x80000001u);
    Check(!ParseHex32("123456789", v) && !ParseHex32("", v) && !ParseHex32("x1", v));
    Check(ParseUnsigned("64", 64, v) && v == 64 && !ParseUnsigned("65", 64, v) && !ParseUnsigned("-1", 64, v));
    Check(PlayerBit(0) == 0 && PlayerBit(65) == 0 && PlayerBit(64) == (std::uint64_t{ 1 } << 63));
}

static void TestSettings()
{
    const Settings d = ParseSettingsText("");
    Check(d.enabled && d.bitrate == 32000 && d.fec && d.mode == TransmitMode::FollowGame && d.positional && d.agc);
    Check(!d.loopback && d.testToneHz == 0.0f && d.pushToTalkKey.empty());
    const Settings s = ParseSettingsText(
        "// comment\n"
        "OpusVoiceEnabled=false\n"
        "OpusVoiceBitrate=999999   # clamps to 64 kbps\n"
        "opusvoicemode = vad\n"
        "OpusVoiceVolume=1.5\n"
        "OpusVoiceMicGain=-3\n"
        "OpusVoiceVadSensitivity=0.8\n"
        "OpusVoicePositional=off\n"
        "OpusVoiceRadioVolume=2\n"
        "OpusVoiceSpatialDistanceMeters=1\n"
        "OpusVoiceAgcMaxGain=99\n"
        "OpusVoicePushToTalkKey= V \n"
        "OpusVoiceTestToneHz=440\n"
        "OpusVoiceFec=0\r\n"
        "OpusVoiceExpectedLossPercent=abc\n");
    Check(!s.enabled && s.bitrate == 64000 && s.mode == TransmitMode::VoiceActivation);
    Check(std::fabs(s.volume - 1.5f) < 1e-6f && s.micGain == 0.0f && std::fabs(s.vadSensitivity - 0.8f) < 1e-6f);
    Check(!s.positional && s.radioVolume == 1.0f && s.spatialDistanceMeters == 2.0f && s.agcMaxGain == 16.0f);
    Check(s.pushToTalkKey == "V" && s.testToneHz == 440.0f && !s.fec && s.expectedLossPercent == 5);
    // Later lines win (config2.txt appended after config.txt).
    Check(ParseSettingsText("OpusVoiceBitrate=24000\nOpusVoiceBitrate=16000\n").bitrate == 16000);
    Check(ParseSettingsText("OpusVoiceMode=ptt\n").mode == TransmitMode::PushToTalk);
    Check(ParseSettingsText("OpusVoiceMode=nonsense\n").mode == TransmitMode::FollowGame);
    Check(ParseSettingsText("OpusVoiceMode=game\n").mode == TransmitMode::FollowGame);
    Check(ParseSettingsText("OpusVoiceMode=Auto\n").mode == TransmitMode::FollowGame);
}

// 2.0.10: Opus voice follows the game's voice settings (voice_enable,
// voice_vox, voice_scale, volume).
static void TestGameVoiceSettings()
{
    Settings s;   // OpusVoiceMode=game
    GameVoiceSettings g;
    // Cvars not read yet: push to talk, settings unchanged.
    Settings e = ResolveWithGame(s, g);
    Check(e.enabled && e.mode == TransmitMode::PushToTalk && e.volume == 1.0f);
    // The game's Open mic -> voice activation; Push to talk -> push to talk.
    g.known = true; g.openMic = true;
    Check(ResolveWithGame(s, g).mode == TransmitMode::VoiceActivation);
    g.openMic = false;
    Check(ResolveWithGame(s, g).mode == TransmitMode::PushToTalk);
    // An explicit mode wins over the game's setting.
    Settings ptt = s; ptt.mode = TransmitMode::PushToTalk;
    Settings vad = s; vad.mode = TransmitMode::VoiceActivation;
    g.openMic = true;
    Check(ResolveWithGame(ptt, g).mode == TransmitMode::PushToTalk);
    g.openMic = false;
    Check(ResolveWithGame(vad, g).mode == TransmitMode::VoiceActivation);
    // The game's voice disabled -> Opus off too (and never on when the key is off).
    g.enabled = false;
    Check(!ResolveWithGame(s, g).enabled);
    g.enabled = true;
    Settings off = s; off.enabled = false;
    Check(!ResolveWithGame(off, g).enabled && ResolveWithGame(s, g).enabled);
    // Playback volume: OpusVoiceVolume x voice_scale x volume, clamped.
    g.receiveScale = 0.5f; g.masterVolume = 0.8f;
    Check(std::fabs(ResolveWithGame(s, g).volume - 0.4f) < 1e-5f);
    Settings loud = s; loud.volume = 2.0f;
    g.receiveScale = 5.0f; g.masterVolume = 3.0f;
    Check(ResolveWithGame(loud, g).volume == 2.0f);
    g.receiveScale = -1.0f;
    Check(ResolveWithGame(loud, g).volume == 0.0f);
    GameVoiceSettings a, b;
    Check(SameGameVoice(a, b));
    b.receiveScale = 0.9f;
    Check(!SameGameVoice(a, b));
}

// 2.0.10: a peer's stock voice is dropped only while its Opus voice arrives.
static void TestStockVoiceGate()
{
    double hold = -1e30;
    // A peer that never sent Opus (open mic in the game, Opus waiting for push to talk).
    Check(!DropStockVoice(true, 1000.0, hold));
    // Not a peer: never dropped.
    hold = StockVoiceHoldUntil(false, 1000.0);
    Check(!DropStockVoice(false, 1001.0, hold));
    // Opus arriving: dropped, also across gaps of bursty delivery.
    Check(DropStockVoice(true, 1001.0, hold));
    Check(DropStockVoice(true, 1000.0 + kStockVoiceHoldMs - 1.0, hold));
    // Opus stopped without an End frame (lost): the game's voice plays again.
    Check(!DropStockVoice(true, 1000.0 + kStockVoiceHoldMs + 1.0, hold));
    // The End frame: only the jitter buffer's tail is covered.
    hold = StockVoiceHoldUntil(true, 5000.0);
    Check(DropStockVoice(true, 5000.0 + kStockVoiceEndHoldMs - 1.0, hold));
    Check(!DropStockVoice(true, 5000.0 + kStockVoiceEndHoldMs + 1.0, hold));
    // 2.0.12: the unreliable relay holds the game's voice back 300 ms only,
    // and never while the talker's jitter buffer starves.
    hold = StockVoiceHoldUntil(false, 8000.0, true);
    Check(DropStockVoice(true, 8000.0 + kStockVoiceHoldUnreliableMs - 1.0, hold));
    Check(!DropStockVoice(true, 8000.0 + kStockVoiceHoldUnreliableMs + 1.0, hold));
    Check(!DropStockVoice(true, 8001.0, hold, true));
    Check(kStockVoiceHoldUnreliableMs == 300.0 && kStockVoiceHoldMs == 1500.0);
}

// 2.0.10: the VR voice defaults run once (vr/config_migrations_applied.txt).
static void TestVrVoiceDefaultsState()
{
    const std::string id = kVrVoiceDefaultsId;
    Check(!MigrationStateHasId("", id));
    const std::string fresh = MigrationStateWithId("", id);
    Check(MigrationStateHasId(fresh, id) && fresh.find("# L4D2VR") == 0);
    const std::string existing = "# header\n2026-11-03_magazine_interaction_on\n2026-11-04_pavlov_toggle_grip";
    const std::string added = MigrationStateWithId(existing, id);
    Check(added == existing + "\n" + id + "\n");
    Check(MigrationStateHasId(added, "2026-11-04_pavlov_toggle_grip") && MigrationStateHasId(added, id));
    Check(MigrationStateWithId(added, id) == added);   // once
    Check(MigrationStateHasId("  " + id + "  # note\r\n", id));
    Check(!MigrationStateHasId("# " + id + "\n", id));
    Check(!MigrationStateHasId(id + "_other\n", id));
    // 2.0.11: "Voice: Disabled" is kept (no open mic for a player who turned voice off).
    Check(!ShouldApplyVrVoiceDefaults(0));
    Check(ShouldApplyVrVoiceDefaults(1));
    // Open mic, voice on, full receive volume.
    bool vox = false, scale = false, enable = false;
    for (const GameCvarDefault& d : kVrVoiceCvarDefaults)
    {
        const std::string name = d.name, value = d.value;
        if (name == "voice_vox" && value == "1") vox = true;
        if (name == "voice_scale" && value == "1") scale = true;
        if (name == "voice_enable" && value == "1") enable = true;
    }
    Check(vox && scale && enable);
}

static void FillTone(std::int16_t* pcm, int n, double hz, double amp, int offset)
{
    for (int i = 0; i < n; ++i)
        pcm[i] = static_cast<std::int16_t>(amp * std::sin(2.0 * 3.14159265358979 * hz * (offset + i) / kSampleRate));
}

static void FillNoise(std::int16_t* pcm, int n, int amp, std::uint32_t& rng)
{
    for (int i = 0; i < n; ++i) { rng = rng * 1664525u + 1013904223u; pcm[i] = static_cast<std::int16_t>(int(rng >> 16) % (2 * amp + 1) - amp); }
}

// Synthetic speech: a 140 Hz voice with harmonics, in syllables (~5/s) with
// short gaps between words and a pause between phrases; level = RMS of the
// voiced syllables. Plus steady noise. Returns per-frame "voiced" flags.
struct SpeechSynth
{
    double level = 300.0;
    int sample = 0;
    bool Fill(std::int16_t* pcm, int n, int noiseAmp, std::uint32_t& rng)
    {
        bool voicedFrame = false;
        for (int i = 0; i < n; ++i, ++sample)
        {
            const double t = double(sample) / kSampleRate;
            const double phrase = std::fmod(t, 3.0);              // 2.4 s of words, 0.6 s pause
            const double syl = std::fmod(t, 0.2);                  // 160 ms syllable, 40 ms gap
            double env = 0.0;
            if (phrase < 2.4 && syl < 0.16) env = std::sin(3.14159265358979 * syl / 0.16);
            if (env > 0.5) voicedFrame = true;
            double v = 0.0;
            for (int h = 1; h <= 5; ++h) v += std::sin(2.0 * 3.14159265358979 * 140.0 * h * t) / h;
            // sum of 1/h harmonics has RMS ~0.86; the envelope's peak part ~1.
            double x = level / 0.86 * 1.2 * env * v;
            rng = rng * 1664525u + 1013904223u;
            x += noiseAmp > 0 ? double(int(rng >> 16) % (2 * noiseAmp + 1) - noiseAmp) : 0.0;
            pcm[i] = static_cast<std::int16_t>(std::clamp(x, -32768.0, 32767.0));
        }
        return voicedFrame;
    }
};

struct VadRun { int frames = 0, open = 0, voiced = 0, voicedOpen = 0, spurts = 0; };

// Runs `seconds` of speech at `level` over uniform noise (+-noiseAmp: RMS = amp/sqrt(3)).
static VadRun RunSpeech(double level, int noiseAmp, float sens, double seconds, int warmupFrames = 100)
{
    Vad vad;
    std::int16_t pcm[kFrameSamples];
    std::uint32_t rng = 99u;
    for (int i = 0; i < warmupFrames; ++i) { FillNoise(pcm, kFrameSamples, noiseAmp, rng); vad.Update(pcm, kFrameSamples, sens); }
    SpeechSynth sp; sp.level = level;
    VadRun r;
    bool was = vad.Active();
    const int frames = static_cast<int>(seconds * 50.0);
    for (int i = 0; i < frames; ++i)
    {
        const bool voiced = sp.Fill(pcm, kFrameSamples, noiseAmp, rng);
        const bool open = vad.Update(pcm, kFrameSamples, sens);
        ++r.frames; r.open += open; r.voiced += voiced; r.voicedOpen += voiced && open;
        if (open && !was) ++r.spurts;
        was = open;
    }
    return r;
}

static void TestVad()
{
    std::int16_t pcm[kFrameSamples];
    std::uint32_t rng = 7u;
    Vad vad;
    // Steady room noise never opens the gate.
    for (int i = 0; i < 200; ++i) { FillNoise(pcm, kFrameSamples, 150, rng); Check(!vad.Update(pcm, kFrameSamples, 0.55f)); }
    // Speech-level tone opens after two frames.
    FillTone(pcm, kFrameSamples, 300.0, 6000.0, 0);
    Check(!vad.Update(pcm, kFrameSamples, 0.55f));
    Check(vad.Update(pcm, kFrameSamples, 0.55f) && vad.Talkspurts() == 1u && vad.SpeechFrame());
    // Hangover: stays open through kHangoverFrames-1 quiet frames, closes on the next.
    for (int i = 0; i < Vad::kHangoverFrames - 1; ++i) { FillNoise(pcm, kFrameSamples, 150, rng); Check(vad.Update(pcm, kFrameSamples, 0.55f)); }
    FillNoise(pcm, kFrameSamples, 150, rng);
    Check(!vad.Update(pcm, kFrameSamples, 0.55f));
    Check(Vad::kHangoverFrames * kFrameMs == 600 && Vad::kPrerollFrames * kFrameMs == 100);   // 2.0.12: 600 ms hangover
    // Quiet speech: a sensitive gate opens, an insensitive one does not.
    Vad sensitive, deaf;
    for (int i = 0; i < 100; ++i)
    {
        FillNoise(pcm, kFrameSamples, 60, rng);
        sensitive.Update(pcm, kFrameSamples, 1.0f);
        deaf.Update(pcm, kFrameSamples, 0.0f);
    }
    bool openS = false, openD = false;
    for (int i = 0; i < 4; ++i)
    {
        FillTone(pcm, kFrameSamples, 250.0, 450.0, i * kFrameSamples);
        openS = sensitive.Update(pcm, kFrameSamples, 1.0f);
        openD = deaf.Update(pcm, kFrameSamples, 0.0f);
    }
    Check(openS && !openD);
    Check(sensitive.Level() > 0.0f && sensitive.Noise() >= Vad::kMinNoise);
    // Tuning range: 3x..5x the floor, 20..400 RMS absolute.
    Check(std::fabs(Vad::OpenRatio(1.0f) - 3.0f) < 1e-4f && std::fabs(Vad::OpenRatio(0.0f) - 5.0f) < 1e-4f);
    Check(std::fabs(Vad::AbsoluteFloor(0.0f) - 400.0f) < 0.5f && std::fabs(Vad::AbsoluteFloor(1.0f) - 20.0f) < 0.5f);
    Check(Vad::AbsoluteFloor(kDefaultVadSensitivity) < 100.0f);
}

// 2.0.11: quiet microphone speech (RMS ~150-400) opens the gate at the default
// sensitivity over quiet and moderate room noise, and is not cut mid-sentence.
static void TestVadQuietSpeech()
{
    const float sens = kDefaultVadSensitivity;
    // noise RMS: amp 15 -> ~9, 40 -> ~23, 70 -> ~40
    for (int noise : { 0, 15, 40, 70 })
        for (double level : { 150.0, 250.0, 400.0 })
        {
            const VadRun r = RunSpeech(level, noise, sens, 12.0);
            const double voicedOpen = double(r.voicedOpen) / std::max(1, r.voiced);
            if (voicedOpen < 0.9 || r.spurts > 6)
                std::fprintf(stderr, "quiet speech level %.0f noise %d: voiced open %.2f, %d spurts\n", level, noise, voicedOpen, r.spurts);
            Check(voicedOpen >= 0.9);   // the words are sent
            Check(r.spurts <= 6);       // one talkspurt per phrase (4), not one per word
        }
    // The game's sensitive slider (voice_threshold 65 -> ~0.9) opens on RMS 120 over noise RMS ~23.
    const VadRun r = RunSpeech(120.0, 40, SensitivityFromGameThreshold(65.0f), 12.0);
    Check(double(r.voicedOpen) / r.voiced >= 0.9);
}

// Steady noise alone, at several levels, never keeps the gate open; a loud
// noise floor (fan next to the mic) needs louder speech.
static void TestVadNoise()
{
    std::int16_t pcm[kFrameSamples];
    for (float sens : { kDefaultVadSensitivity, 0.9f, 1.0f })
        for (int amp : { 5, 30, 100, 300, 1500, 5000 })
        {
            Vad vad;
            std::uint32_t rng = 3u + static_cast<std::uint32_t>(amp);
            int open = 0;
            for (int i = 0; i < 1500; ++i) { FillNoise(pcm, kFrameSamples, amp, rng); open += vad.Update(pcm, kFrameSamples, sens); }
            Check(open == 0);
        }
    // Noise that grows (a fan turns on, 20 -> ~170 RMS): open at most briefly, then closed for good.
    for (float sens : { kDefaultVadSensitivity, 1.0f })
    {
        Vad vad;
        std::uint32_t rng = 11u;
        for (int i = 0; i < 200; ++i) { FillNoise(pcm, kFrameSamples, 35, rng); vad.Update(pcm, kFrameSamples, sens); }
        int open = 0, openLate = 0;
        for (int i = 0; i < 1000; ++i)
        {
            FillNoise(pcm, kFrameSamples, 300, rng);
            const bool o = vad.Update(pcm, kFrameSamples, sens);
            open += o;
            if (i >= 250) openLate += o;
        }
        Check(open < 250 && openLate == 0);   // < 5 s, then never
    }
    // Loud noise floor (uniform +-1500, RMS ~870): normal speech at 1500 RMS does
    // not get through (below 3x), loud speech at 5000 RMS does.
    const VadRun quiet = RunSpeech(1500.0, 1500, kDefaultVadSensitivity, 9.0);
    const VadRun loud = RunSpeech(5000.0, 1500, kDefaultVadSensitivity, 9.0);
    Check(double(quiet.voicedOpen) / quiet.voiced < 0.2);
    Check(double(loud.voicedOpen) / loud.voiced >= 0.9);
    // After speech ends the gate closes again (noise only).
    {
        Vad vad;
        std::uint32_t rng = 5u;
        SpeechSynth sp; sp.level = 250.0;
        for (int i = 0; i < 300; ++i) { sp.Fill(pcm, kFrameSamples, 40, rng); vad.Update(pcm, kFrameSamples, kDefaultVadSensitivity); }
        int open = 0;
        for (int i = 0; i < 500; ++i) { FillNoise(pcm, kFrameSamples, 40, rng); open += vad.Update(pcm, kFrameSamples, kDefaultVadSensitivity); }
        Check(open <= Vad::kHangoverFrames);
    }
}

// 2.0.11: the game's microphone sensitivity (voice_threshold, 1..2000) drives
// OpusVoiceVadSensitivity=game.
static void TestGameMicSensitivity()
{
    Check(std::fabs(SensitivityFromGameThreshold(2000.0f) - kDefaultVadSensitivity) < 1e-4f);
    Check(std::fabs(SensitivityFromGameThreshold(5000.0f) - kDefaultVadSensitivity) < 1e-4f);
    Check(std::fabs(SensitivityFromGameThreshold(20.0f) - 1.0f) < 1e-4f && SensitivityFromGameThreshold(1.0f) == 1.0f);
    Check(SensitivityFromGameThreshold(-1.0f) == kDefaultVadSensitivity);
    Check(SensitivityFromGameThreshold(NAN) == kDefaultVadSensitivity);
    // Lower threshold = more sensitive (monotonic).
    float last = 0.0f;
    for (float t : { 2000.0f, 1000.0f, 500.0f, 200.0f, 64.968010f, 30.0f, 20.0f })
    {
        const float s = SensitivityFromGameThreshold(t);
        Check(s >= last);
        last = s;
    }
    const float user = SensitivityFromGameThreshold(64.968010f);
    Check(user > 0.85f && user < 0.95f);
    // Settings: game is the default; a number is an explicit override.
    Check(ParseSettingsText("").vadSensitivity == kVadSensitivityGame);
    Check(ParseSettingsText("OpusVoiceVadSensitivity=game\n").vadSensitivity == kVadSensitivityGame);
    Check(ParseSettingsText("OpusVoiceVadSensitivity=-1\n").vadSensitivity == kVadSensitivityGame);
    Check(ParseSettingsText("OpusVoiceVadSensitivity=2\n").vadSensitivity == 1.0f);
    Check(std::fabs(ParseSettingsText("OpusVoiceVadSensitivity=0.3\n").vadSensitivity - 0.3f) < 1e-6f);
    Check(ParseSettingsText("OpusVoiceVadSensitivity=junk\n").vadSensitivity == kVadSensitivityGame);
    Check(ParseSettingsText("").micAgc && !ParseSettingsText("OpusVoiceMicAgc=false\n").micAgc);
    Settings s;
    GameVoiceSettings g;
    Check(ResolveWithGame(s, g).vadSensitivity == kDefaultVadSensitivity);   // cvars not read
    g.known = true;
    Check(ResolveWithGame(s, g).vadSensitivity == kDefaultVadSensitivity);   // voice_threshold not read
    g.micThreshold = 64.968010f;
    Check(std::fabs(ResolveWithGame(s, g).vadSensitivity - user) < 1e-6f);
    Settings fixed = s; fixed.vadSensitivity = 0.3f;
    Check(std::fabs(ResolveWithGame(fixed, g).vadSensitivity - 0.3f) < 1e-6f);   // the override wins
    GameVoiceSettings h = g;
    Check(SameGameVoice(g, h));
    h.micThreshold = 2000.0f;
    Check(!SameGameVoice(g, h));
}

// 2.0.11: the microphone AGC raises quiet speech, leaves loud speech alone,
// never clips, and learns nothing from noise.
static void TestMicAgc()
{
    std::int16_t pcm[kFrameSamples];
    MicAgc agc;
    Check(agc.Gain() == 1.0f);
    for (int i = 0; i < 200; ++i) agc.Observe(300.0f);   // quiet speech
    Check(agc.Gain() > 3.9f && agc.Gain() <= MicAgc::kMaxGain);
    FillTone(pcm, kFrameSamples, 200.0, 425.0, 0);   // RMS ~300
    agc.Apply(pcm, kFrameSamples);
    agc.Apply(pcm, kFrameSamples);   // second frame: the ramp has reached the gain
    FillTone(pcm, kFrameSamples, 200.0, 425.0, 0);
    agc.Apply(pcm, kFrameSamples);
    Check(Vad::FrameRms(pcm, kFrameSamples) > 1100.0f);
    // A loud peak is never clipped.
    FillTone(pcm, kFrameSamples, 200.0, 20000.0, 0);
    agc.Apply(pcm, kFrameSamples);
    agc.Apply(pcm, kFrameSamples);
    Check(!FrameClipped(pcm, kFrameSamples));
    // Loud speech: never lowered (gain 1).
    MicAgc loud;
    for (int i = 0; i < 200; ++i) loud.Observe(8000.0f);
    Check(loud.Gain() == 1.0f);
    // Nothing observed (noise only, gate closed): no gain.
    MicAgc idle;
    for (int i = 0; i < 200; ++i) idle.Observe(0.0f);
    Check(idle.Gain() == 1.0f);
    // Level statistics.
    Vad vad;
    MicLevelStats st;
    std::uint32_t rng = 1u;
    for (int i = 0; i < 50; ++i) { FillNoise(pcm, kFrameSamples, 40, rng); vad.Update(pcm, kFrameSamples, 0.6f); st.Add(vad, false, 0.6f, 1.0f); }
    for (int i = 0; i < 50; ++i) { FillTone(pcm, kFrameSamples, 200.0, 32767.0, i * kFrameSamples); vad.Update(pcm, kFrameSamples, 0.6f); st.Add(vad, FrameClipped(pcm, kFrameSamples), 0.6f, 1.0f); }
    Check(st.frames == 100 && st.clippedFrames == 50 && st.openFrames == 49 && st.speechFrames == 49 && st.talkspurts == 1);
    Check(st.OpenPercent() > 48.0f && st.SpeechAverageRms() > 20000.0f && st.speechPeak > 20000.0f && st.AverageRms() > 10000.0f);
    Check(st.noise > 0.0f && st.openAt > st.noise);
}

static void TestTransmitter()
{
    Transmitter tx;
    // Push-to-talk: press -> new spurt, encode; release -> 8 tail frames, then End.
    Transmitter::Step s = tx.Update(true, true, true, 3);
    Check(s.resetEncoder && s.encode && s.prerollFrames == 0 && !s.sendEnd && tx.Transmitting());
    Frame f;
    tx.Stamp(f, false);
    Check((f.flags & kFlagStart) && f.talkspurt == 1 && f.sequence == 0);
    s = tx.Update(true, true, true, 3);
    Check(!s.resetEncoder && s.encode);
    tx.Stamp(f, false);
    Check(!(f.flags & kFlagStart) && f.sequence == 1);
    for (int i = 0; i < Transmitter::kPttTailFrames; ++i) { s = tx.Update(false, true, true, 3); Check(s.encode && !s.sendEnd); }
    s = tx.Update(false, true, true, 3);
    Check(!s.encode && s.sendEnd && !tx.Transmitting());
    tx.Stamp(f, true);
    Check(f.flags == kFlagEnd && f.sequence == 2);
    s = tx.Update(false, true, true, 3);
    Check(!s.encode && !s.sendEnd);
    // Voice activation: pre-roll first, no tail.
    s = tx.Update(true, false, true, 3);
    Check(s.resetEncoder && s.prerollFrames == 3 && s.encode);
    tx.Stamp(f, false);
    Check((f.flags & kFlagStart) && f.talkspurt == 2);
    s = tx.Update(false, false, true, 3);
    Check(s.sendEnd && !s.encode);
    // The session closing mid-spurt ends it once.
    tx.Update(true, true, true, 0);
    s = tx.Update(true, true, false, 0);
    Check(s.sendEnd && !s.encode);
    s = tx.Update(true, true, false, 0);
    Check(!s.sendEnd && !s.encode);
}

struct Playout
{
    std::vector<JitterBuffer::Action> actions;
    std::vector<std::uint16_t> sequences;
    std::vector<bool> discarded;
};

static void Pull(JitterBuffer& jb, double now, Playout& p, bool lastQuiet = false)
{
    const JitterBuffer::Output o = jb.Next(now, lastQuiet);
    p.actions.push_back(o.action);
    p.sequences.push_back(o.frame.sequence);
    p.discarded.push_back(o.discard);
}

static int CountAction(const Playout& p, JitterBuffer::Action a)
{
    int n = 0;
    for (auto x : p.actions) n += x == a;
    return n;
}

static void TestJitterSteady()
{
    // 50 frames at a steady 20 ms with a fixed 35 ms network delay, then End.
    JitterBuffer jb;
    Playout p;
    double now = 0.0;
    int sent = 0;
    for (int tick = 0; tick < 200; ++tick, now += 10.0)
    {
        const double sendTime = sent * 20.0;
        if (sent <= 50 && now >= sendTime + 35.0)
        {
            jb.Insert(sent < 50 ? MakeFrame(static_cast<std::uint16_t>(1000 + sent), 4, sent == 0 ? kFlagStart : 0, 40)
                                : MakeFrame(static_cast<std::uint16_t>(1000 + sent), 4, kFlagEnd, 0), now);
            ++sent;
        }
        if (tick % 2 == 0) Pull(jb, now, p);
    }
    Check(CountAction(p, JitterBuffer::Action::Decode) == 50);
    Check(CountAction(p, JitterBuffer::Action::End) == 1);
    Check(CountAction(p, JitterBuffer::Action::Conceal) == 0 && CountAction(p, JitterBuffer::Action::DecodeFec) == 0);
    // In order, starting after the 60 ms target.
    std::uint16_t expect = 1000;
    for (std::size_t i = 0; i < p.actions.size(); ++i)
        if (p.actions[i] == JitterBuffer::Action::Decode) Check(p.sequences[i] == expect++);
    Check(!jb.Playing() && jb.GetStats().talkspurts == 1);
    std::size_t firstDecode = 0;
    while (p.actions[firstDecode] != JitterBuffer::Action::Decode) ++firstDecode;
    Check(firstDecode * 20.0 >= 35.0 + JitterBuffer::kMinTargetMs - 20.0);
}

static void TestJitterLoss()
{
    // Frames 5 and 9, 10 are lost: 5 is recovered from 6's FEC, 9 is concealed
    // (10 is not there for FEC) and 10 from 11's FEC.
    JitterBuffer jb;
    for (int i = 0; i < 20; ++i)
        if (i != 5 && i != 9 && i != 10) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, i == 0 ? kFlagStart : 0, 30), 0.0);
    Playout p;
    for (int tick = 0; tick < 20; ++tick) Pull(jb, 100.0 + tick * 20.0, p);
    Check(p.actions[5] == JitterBuffer::Action::DecodeFec && p.sequences[5] == 6);
    Check(p.actions[6] == JitterBuffer::Action::Decode && p.sequences[6] == 6);
    Check(p.actions[9] == JitterBuffer::Action::Conceal);
    Check(p.actions[10] == JitterBuffer::Action::DecodeFec && p.sequences[10] == 11);
    Check(p.actions[11] == JitterBuffer::Action::Decode && p.sequences[11] == 11);
    Check(jb.GetStats().fec == 2 && jb.GetStats().concealed == 1);
    // The stream stops without its End frame: brief PLC, then the spurt ends.
    Playout q;
    for (int tick = 0; tick < 10; ++tick) Pull(jb, 600.0 + tick * 20.0, q);
    Check(CountAction(q, JitterBuffer::Action::Conceal) == JitterBuffer::kMaxEmptyConceal);
    Check(q.actions[JitterBuffer::kMaxEmptyConceal] == JitterBuffer::Action::End);
    Check(!jb.Playing());
}

static void TestJitterOrderAndDuplicates()
{
    JitterBuffer jb;
    const int order[] = { 0, 2, 1, 3, 3, 5, 4, 6 };
    for (int i : order) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, i == 0 ? kFlagStart : 0, 20), 0.0);
    Check(jb.GetStats().duplicates == 1 && jb.Count() == 7);
    Playout p;
    for (int tick = 0; tick < 7; ++tick) Pull(jb, 100.0 + tick * 20.0, p);
    for (int i = 0; i < 7; ++i) Check(p.actions[i] == JitterBuffer::Action::Decode && p.sequences[i] == i);
    // A frame arriving after its slot played (7 was rebuilt from 8's FEC) is late.
    jb.Insert(MakeFrame(8, 1, 0, 20), 240.0);
    jb.Insert(MakeFrame(9, 1, 0, 20), 240.0);
    Pull(jb, 240.0, p);
    Check(p.actions.back() == JitterBuffer::Action::DecodeFec && p.sequences.back() == 8);
    jb.Insert(MakeFrame(7, 1, 0, 20), 250.0);
    Check(jb.GetStats().late == 1);
    // 2.0.12: a second copy of a frame already received (the relay's
    // redundancy) is a duplicate, played or not, never "late".
    jb.Insert(MakeFrame(2, 1, 0, 20), 260.0);
    jb.Insert(MakeFrame(9, 1, 0, 20), 260.0);
    Check(jb.GetStats().late == 1 && jb.GetStats().duplicates == 3);
}

static void TestJitterBurstAndGap()
{
    // A 400 ms stall then everything at once (reliable channel after loss):
    // 2.0.12: nothing is thrown away. While the frames are loud every one is
    // played; after quiet frames the excess plays out faster (one frame per
    // 200 ms decoded and not played) until the buffer is back near its target.
    for (bool quiet : { false, true })
    {
        JitterBuffer jb;
        for (int i = 0; i < 5; ++i) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 3, i == 0 ? kFlagStart : 0, 20), i * 20.0);
        Playout p;
        for (int tick = 0; tick < 4; ++tick) Pull(jb, 100.0 + tick * 20.0, p);
        for (int i = 5; i < 30; ++i) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 3, 0, 20), 560.0);
        Check(jb.TargetMs() > JitterBuffer::kMinTargetMs);   // the spread raised the target
        for (int tick = 0; tick < 26; ++tick) Pull(jb, 580.0 + tick * 20.0, p, quiet);
        Check(jb.GetStats().skipped == 0 && jb.GetStats().overflow == 0 && jb.GetStats().late == 0);
        Check(CountAction(p, JitterBuffer::Action::Decode) == 30);   // every frame decoded, in order
        std::uint16_t seq = 0;
        for (std::size_t i = 0; i < p.actions.size(); ++i)
            if (p.actions[i] == JitterBuffer::Action::Decode) Check(p.sequences[i] == seq++);
        int discarded = 0;
        for (bool d : p.discarded) discarded += d;
        Check(static_cast<std::uint32_t>(discarded) == jb.GetStats().accelerated);
        if (!quiet) Check(discarded == 0);
        else Check(discarded >= 1 && discarded <= 3);   // at most one per 200 ms, only over the target
    }
    // A very long stall (64 frames at once) is cut to the target.
    {
        JitterBuffer jb;
        for (int i = 0; i < JitterBuffer::kCapacity; ++i) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 4, i == 0 ? kFlagStart : 0, 20), 0.0);
        Playout p;
        Pull(jb, 0.0, p);
        Check(jb.GetStats().skipped == static_cast<std::uint32_t>(JitterBuffer::kCapacity - jb.TargetMs() / kFrameMs));
        Check(p.actions[0] == JitterBuffer::Action::Decode);
    }
    // Many frames lost upstream: jump to the next frame instead of 600 ms of PLC.
    JitterBuffer gap;
    Playout g;
    for (int i = 0; i < 4; ++i) gap.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, 0, 20), i * 20.0);
    for (int tick = 0; tick < 4; ++tick) Pull(gap, 60.0 + tick * 20.0, g);
    for (int i = 40; i < 44; ++i) gap.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, 0, 20), 130.0);
    for (int tick = 0; tick < 4; ++tick) Pull(gap, 140.0 + tick * 20.0, g);
    Check(CountAction(g, JitterBuffer::Action::Decode) == 8 && CountAction(g, JitterBuffer::Action::Conceal) == 0);
    Check(g.sequences[4] == 40);
}

static void TestJitterStall()
{
    // Frames 5..7 are held up 60 ms by the network (a burst on the reliable
    // channel): the buffer waits for them (PLC meanwhile) instead of dropping them.
    JitterBuffer jb;
    for (int i = 0; i < 5; ++i) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, i == 0 ? kFlagStart : 0, 20), i * 20.0);
    Playout p;
    for (int tick = 0; tick < 5; ++tick) Pull(jb, 80.0 + tick * 20.0, p);
    for (int tick = 0; tick < 3; ++tick) Pull(jb, 180.0 + tick * 20.0, p);   // nothing there yet
    for (int i = 5; i < 10; ++i) jb.Insert(MakeFrame(static_cast<std::uint16_t>(i), 1, 0, 20), 240.0);
    for (int tick = 0; tick < 5; ++tick) Pull(jb, 240.0 + tick * 20.0, p);
    Check(CountAction(p, JitterBuffer::Action::Decode) == 10);
    Check(CountAction(p, JitterBuffer::Action::Conceal) == 3 && jb.GetStats().stalls == 3);
    Check(jb.GetStats().late == 0);
    for (std::size_t i = 0, seq = 0; i < p.actions.size(); ++i)
        if (p.actions[i] == JitterBuffer::Action::Decode) Check(p.sequences[i] == seq++);
}

static void TestJitterTalkspurts()
{
    // Spurt 1 ends while spurt 2's first frames are already buffered: both play fully.
    JitterBuffer jb;
    std::vector<std::pair<double, Frame>> events;
    for (int i = 0; i < 6; ++i) events.push_back({ i * 20.0, MakeFrame(static_cast<std::uint16_t>(i), 1, i == 0 ? kFlagStart : 0, 20) });
    events.push_back({ 120.0, MakeFrame(6, 1, kFlagEnd, 0) });
    for (int i = 7; i < 12; ++i) events.push_back({ 140.0 + (i - 7) * 20.0, MakeFrame(static_cast<std::uint16_t>(i), 2, i == 7 ? kFlagStart : 0, 20) });
    Playout p;
    std::size_t next = 0;
    for (double now = 0.0; now < 700.0; now += 10.0)
    {
        while (next < events.size() && events[next].first <= now) { jb.Insert(events[next].second, now); ++next; }
        if (now >= 60.0 && static_cast<int>(now) % 20 == 0) Pull(jb, now, p);
    }
    Check(CountAction(p, JitterBuffer::Action::Decode) == 11);
    Check(CountAction(p, JitterBuffer::Action::End) >= 1);
    Check(jb.GetStats().talkspurts == 2 && jb.GetStats().skipped == 0);
    // After a long silence the next spurt starts clean.
    jb.Insert(MakeFrame(500, 9, kFlagStart, 20), 5000.0);
    Check(!jb.Playing() && jb.Count() == 1);
}

static void TestNegotiation()
{
    ClientNegotiation n;
    ClientNegotiation::Inputs in;
    in.enabled = true;
    in.serverFeature = false;
    Check(n.Update(in) == -1 && !n.Active());
    in.serverFeature = true;
    in.transmit = true;
    in.nowMs = 1000.0;
    Check(n.Update(in) == int(kHelloReceive | kHelloTransmit));
    Check(n.Update(in) == -1);                                     // no repeat at once
    in.nowMs = 2600.0;
    Check(n.Update(in) == int(kHelloReceive | kHelloTransmit));    // retry
    n.OnPeers(1, 0);
    Check(n.Peers() == 0u);                                        // not before the ack
    n.OnAck(1);
    Check(n.Active() && n.TransmitAllowed());
    // 2.0.12: a 2.0.11 server acks 1 (reliable relay), a 2.0.12 one 2.
    Check(!n.UnreliableRelay() && n.AckVersion() == 1u);
    n.OnAck(2);
    Check(n.UnreliableRelay() && n.AckVersion() == 2u);
    n.OnAck(7);   // a future server: what this client knows
    Check(n.AckVersion() == kRelayProtocolVersion);
    n.OnAck(1);
    Check(!n.UnreliableRelay());
    in.nowMs = 9000.0;
    Check(n.Update(in) == -1);                                     // acked: no retries
    n.OnPeers(0x5u, 0x1u);
    Check(n.DropStockVoiceFrom(1) && !n.DropStockVoiceFrom(2) && n.DropStockVoiceFrom(3) && n.DropStockVoiceFrom(33));
    // Loopback changes the flags: a new hello, the ack stays valid.
    in.loopback = true;
    Check(n.Update(in) == int(kHelloReceive | kHelloTransmit | kHelloLoopback));
    // Microphone lost: receive only.
    in.transmit = false;
    in.loopback = false;
    Check(n.Update(in) == int(kHelloReceive));
    Check(n.Active() && !n.TransmitAllowed());
    // Disabled: one opt-out hello (flags 0), then silence.
    in.enabled = false;
    Check(n.Update(in) == 0 && !n.Active() && !n.DropStockVoiceFrom(1));
    Check(n.Update(in) == -1);
    // Retries stop after kHelloAttempts without an ack.
    ClientNegotiation r;
    in.enabled = true;
    int hellos = 0;
    for (int i = 0; i < 40; ++i) { in.nowMs = 20000.0 + i * 500.0; hellos += r.Update(in) >= 0; }
    // Four quick hellos, then one every 6 s (a lost ack never ends voice for good).
    Check(hellos == ClientNegotiation::kHelloAttempts + 2 && !r.Active());
    // A new server feature ack restarts the handshake.
    r.Restart();
    Check(r.Update(in) == int(kHelloReceive));
    // Old protocol acks are ignored.
    r.OnAck(0);
    Check(!r.Active());
    // A repeated bundle: one more hello, the session stays active.
    r.OnAck(1);
    Check(r.Active());
    in.nowMs += 100.0;
    Check(r.Update(in) == -1);
    r.Refresh();
    Check(r.Active() && r.Update(in) == int(kHelloReceive));
    Check(r.Update(in) == -1 && r.Active());

    // 2.0.11: no stock voice filter -> no kHelloReceive (heard once, through
    // the game's voice); our own voice still goes out; nothing to say -> opt out.
    ClientNegotiation f;
    ClientNegotiation::Inputs fi;
    fi.enabled = fi.serverFeature = true;
    fi.transmit = true;
    fi.receive = false;
    Check(f.Update(fi) == int(kHelloTransmit));
    f.OnAck(1);
    Check(f.Active() && f.TransmitAllowed());
    fi.loopback = true;   // loopback needs the relay to send to us
    Check(f.Update(fi) == int(kHelloReceive | kHelloTransmit | kHelloLoopback));
    fi.loopback = false;
    fi.transmit = false;
    Check(f.Update(fi) == 0 && !f.Active());
    Check(f.Update(fi) == -1);

    // 2.0.11: a stall restarts the handshake (B09): hello again, same flags.
    ClientNegotiation g;
    ClientNegotiation::Inputs gi;
    gi.enabled = gi.serverFeature = gi.transmit = true;
    Check(g.Update(gi) == int(kHelloReceive | kHelloTransmit));
    g.OnAck(1);
    Check(g.Update(gi) == -1 && g.Active());
    g.Restart();
    Check(!g.Active() && g.Update(gi) == int(kHelloReceive | kHelloTransmit));
    g.OnAck(1);
    Check(g.Active());
}

static void TestCapturePolicy()
{
    using A = CapturePolicy::Action;
    CapturePolicy p;
    CapturePolicy::Inputs in;
    in.nowMs = 1000.0;
    Check(p.Update(in) == A::None);                       // relay not active
    in.active = true;
    in.transmitAllowed = true;
    Check(p.Update(in) == A::Open);                       // open mic: open
    // waveInOpen failed -> retried after the failure back-off (B45), even
    // though the hello without transmit took the transmit permission away.
    p.OpenFailed(in.nowMs);
    in.captureFailed = true;
    in.transmitAllowed = false;
    in.nowMs += 5000.0;
    Check(p.Update(in) == A::None);
    in.nowMs += CapturePolicy::kCaptureFailedRetryMs;
    Check(p.Update(in) == A::Open);
    // It worked: open, the new hello is acked within kMinOpenMs -> stays open.
    in.captureFailed = false;
    in.open = true;
    in.nowMs += 500.0;
    Check(p.Update(in) == A::None);
    in.transmitAllowed = true;
    in.nowMs += 2000.0;
    Check(p.Update(in) == A::None);
    // Transmit revoked: closed.
    in.transmitAllowed = false;
    in.nowMs += 10.0;
    Check(p.Update(in) == A::Close);
    in.open = false;
    // Push to talk (S19): closed until the first press, open while used,
    // closed kPttIdleCloseMs after the last press.
    CapturePolicy t;
    CapturePolicy::Inputs ti;
    ti.active = ti.transmitAllowed = ti.pushToTalk = true;
    ti.nowMs = 1000.0;
    Check(t.Update(ti) == A::None);
    ti.pttHeld = true;
    Check(t.Update(ti) == A::Open);
    ti.open = true;
    ti.pttHeld = false;
    ti.nowMs += 30000.0;
    Check(t.Update(ti) == A::None);
    ti.nowMs += CapturePolicy::kPttIdleCloseMs;
    Check(t.Update(ti) == A::Close);
    // Session over: closed at once.
    CapturePolicy u;
    CapturePolicy::Inputs ui;
    ui.active = ui.transmitAllowed = true;
    ui.nowMs = 1.0;
    Check(u.Update(ui) == A::Open);
    ui.open = true;
    ui.active = false;
    Check(u.Update(ui) == A::Close);
}

static void TestOutputHealth()
{
    // B26: stock voice is dropped only while Opus can really play.
    Check(!OutputPlaying(false, 1000.0, 999.0));               // timer clock / no device
    Check(OutputPlaying(true, 1000.0, 900.0));
    Check(!OutputPlaying(true, 1000.0, 1000.0 - kOutputHealthyMs - 1.0));
    Check(!OutputStalled(false, 1e9, 0.0));
    Check(!OutputStalled(true, 1000.0, 900.0));
    Check(OutputStalled(true, 5000.0, 1000.0));
}

static void TestSpatial()
{
    Settings s;
    const Vec3 listener{ 0.0f, 0.0f, 64.0f };
    // In front at 1 m: centred, full level.
    Gains g = SpatialGains(listener, 0.0f, Vec3{ 39.37f, 0.0f, 64.0f }, s);
    Check(std::fabs(g.left - g.right) < 1e-3f && g.left > 0.95f);
    // To the right (yaw 0 looks along +x; right is -y): louder in the right ear.
    g = SpatialGains(listener, 0.0f, Vec3{ 0.0f, -80.0f, 64.0f }, s);
    Check(g.right > g.left * 2.0f);
    // Turning the head 180 degrees swaps the ears.
    const Gains turned = SpatialGains(listener, 180.0f, Vec3{ 0.0f, -80.0f, 64.0f }, s);
    Check(std::fabs(turned.left - g.right) < 1e-3f && std::fabs(turned.right - g.left) < 1e-3f);
    // Left at yaw 90 (looking along +y, right is +x): speaker at -x is on the left.
    g = SpatialGains(listener, 90.0f, Vec3{ -80.0f, 0.0f, 64.0f }, s);
    Check(g.left > g.right * 2.0f);
    // Farther is quieter, but never below the radio floor; beyond the spatial
    // distance it is a centred radio voice.
    const Gains near = SpatialGains(listener, 0.0f, Vec3{ 2.0f * 39.37f, 0.0f, 64.0f }, s);
    const Gains mid = SpatialGains(listener, 0.0f, Vec3{ 8.0f * 39.37f, 0.0f, 64.0f }, s);
    const Gains far = SpatialGains(listener, 0.0f, Vec3{ 100.0f * 39.37f, 0.0f, 64.0f }, s);
    Check(near.left > mid.left && mid.left >= s.radioVolume * 0.85f - 1e-4f);
    Check(std::fabs(far.left - s.radioVolume) < 1e-3f && std::fabs(far.right - s.radioVolume) < 1e-3f);
    s.positional = false;
    g = SpatialGains(listener, 0.0f, Vec3{ 0.0f, -80.0f, 64.0f }, s);
    Check(g.left == 1.0f && g.right == 1.0f);
}

static void TestAgcAndLimit()
{
    std::int16_t pcm[kFrameSamples];
    Agc agc;
    float rms = 0.0f;
    for (int frame = 0; frame < 120; ++frame)
    {
        FillTone(pcm, kFrameSamples, 220.0, 900.0, frame * kFrameSamples);   // a quiet microphone
        agc.Process(pcm, kFrameSamples, true, 6.0f);
        double sum = 0.0;
        for (int i = 0; i < kFrameSamples; ++i) sum += double(pcm[i]) * pcm[i];
        rms = static_cast<float>(std::sqrt(sum / kFrameSamples));
    }
    Check(rms > 3000.0f && rms < 6000.0f && agc.Gain() > 4.0f && agc.Gain() <= 6.0f + 1e-3f);
    // Loud input is never pushed into clipping.
    Agc loud;
    for (int frame = 0; frame < 20; ++frame)
    {
        FillTone(pcm, kFrameSamples, 220.0, 30000.0, frame * kFrameSamples);
        loud.Process(pcm, kFrameSamples, true, 16.0f);
        for (int i = 0; i < kFrameSamples; ++i) Check(pcm[i] > -32768 && pcm[i] < 32767);
    }
    Check(loud.Gain() < 1.0f);
    // Disabled: untouched.
    FillTone(pcm, kFrameSamples, 220.0, 900.0, 0);
    const std::int16_t before = pcm[100];
    Agc off;
    off.Process(pcm, kFrameSamples, false, 6.0f);
    Check(pcm[100] == before);
    float prev = -10.0f;
    for (float x = -4.0f; x <= 4.0f; x += 0.01f)
    {
        const float y = SoftLimit(x);
        Check(y >= prev && std::fabs(y) < 1.0f);
        prev = y;
    }
    Check(SoftLimit(0.5f) == 0.5f);
}

static void TestTone()
{
    ToneSource tone;
    tone.Configure(440.0);
    std::vector<std::int16_t> pcm(kSampleRate / 2);
    tone.Fill(pcm.data(), static_cast<int>(pcm.size()));
    Check(ToneToNoiseDb(pcm.data(), static_cast<int>(pcm.size()), 440.0) > 30.0);
    std::uint32_t rng = 3u;
    FillNoise(pcm.data(), static_cast<int>(pcm.size()), 8000, rng);
    Check(ToneToNoiseDb(pcm.data(), static_cast<int>(pcm.size()), 440.0) < 10.0);
    // On/off pattern: the off part is near-silent noise.
    ToneSource pulsed;
    pulsed.Configure(440.0, 100.0, 100.0);
    std::vector<std::int16_t> p(kSampleRate / 5);
    pulsed.Fill(p.data(), static_cast<int>(p.size()));
    int loudOn = 0, loudOff = 0;
    for (int i = 0; i < kSampleRate / 10; ++i) loudOn = std::max(loudOn, std::abs(int(p[static_cast<std::size_t>(i)])));
    for (int i = kSampleRate / 10; i < kSampleRate / 5; ++i) loudOff = std::max(loudOff, std::abs(int(p[static_cast<std::size_t>(i)])));
    Check(loudOn > 8000 && loudOff <= 20);
}

// ---- server relay --------------------------------------------------------------------
namespace
{
    struct FakeHost final : l4d2vr_voice_server::RelayHost
    {
        std::map<int, std::vector<std::string>> sent;
        bool connected[kMaxPlayers + 1]{};
        bool deaf[kMaxPlayers + 1][kMaxPlayers + 1]{};   // [receiver][sender]
        std::uint64_t now = 1000u;
        bool Connected(int i) const override { return i >= 1 && i <= kMaxPlayers && connected[i]; }
        void Send(int i, const char* text) override { sent[i].push_back(text); }
        bool CanHear(int r, int s) const override { return !deaf[r][s]; }
        std::uint64_t NowMs() const override { return now; }
        std::vector<std::string> logs;
        void Log(const char* line) override { logs.push_back(line); }
        int Count(int i, const char* prefix) const
        {
            auto it = sent.find(i);
            if (it == sent.end()) return 0;
            int n = 0;
            for (const auto& t : it->second) n += t.rfind(prefix, 0) == 0;
            return n;
        }
    };

    bool Dispatch(l4d2vr_voice_server::Relay& relay, FakeHost& host, int index, std::vector<std::string> args)
    {
        std::vector<const char*> argv;
        for (const auto& a : args) argv.push_back(a.c_str());
        return relay.ClientCommand(host, index, static_cast<int>(argv.size()), argv.data());
    }
}

static void TestRelay()
{
    using l4d2vr_voice_server::Relay;
    FakeHost host;
    for (int i = 1; i <= 4; ++i) host.connected[i] = true;
    Relay relay;
    relay.SetClientMax(8);
    char text[kMaxFrameTextChars + 1] = {};
    Check(EncodeFrameText(MakeFrame(1, 1, kFlagStart, 50), text, sizeof(text)));

    // Disabled (server without the feature): commands are consumed, nothing sent.
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_hello", "1", "3" }));
    Check(host.sent.empty());
    Check(!Dispatch(relay, host, 1, { "l4d2vr_pose_hello", "2" }));   // not ours
    relay.SetEnabled(true);

    // Player 1 talks and listens; 2 listens; 3 is a vanilla client; 4 listens but cannot hear 1.
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_hello", "1", "3" }));
    Check(host.Count(1, "l4d2vr_voice_ack 1") == 1);
    Check(host.Count(1, "l4d2vr_voice_peers 1 0") == 1);
    Check(Dispatch(relay, host, 2, { "l4d2vr_voice_hello", "1", "1" }));
    Check(host.Count(2, "l4d2vr_voice_ack 1") == 1 && host.Count(2, "l4d2vr_voice_peers 1 0") == 1);
    Check(host.Count(1, "l4d2vr_voice_peers") == 1);    // the talker set did not change
    Check(Dispatch(relay, host, 4, { "l4d2vr_voice_hello", "1", "1" }));
    host.deaf[4][1] = true;
    Check(relay.TalkerMask() == PlayerBit(1));

    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_up", text }));
    const std::string rx = std::string("l4d2vr_voice_rx 1 ") + text + "\n";
    Check(host.Count(2, rx.c_str()) == 1);
    Check(host.Count(1, "l4d2vr_voice_rx") == 0);        // no loopback asked
    Check(host.Count(3, "l4d2vr_voice_rx") == 0);        // vanilla client never gets Opus
    Check(host.Count(4, "l4d2vr_voice_rx") == 0);        // game rules: cannot hear
    Check(relay.RelayedTotal() == 1 && relay.DeliveredTotal() == 1);
    Check(relay.Client(1)->deliveredFrames == 1u && relay.Client(1)->blockedMask == PlayerBit(4));

    // A listener cannot send; malformed frames are rejected.
    Check(Dispatch(relay, host, 2, { "l4d2vr_voice_up", text }));
    Check(host.Count(1, "l4d2vr_voice_rx") == 0);
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_up", "!!!" }));
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_up" }));
    Check(relay.Client(1)->rejectedFrames == 1 && relay.RelayedTotal() == 1);

    // Loopback: the talker hears itself.
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_hello", "1", "7" }));
    Check(Dispatch(relay, host, 1, { "l4d2vr_voice_up", text }));
    Check(host.Count(1, "l4d2vr_voice_rx 1 ") == 1);

    // Rate limit: a flood is cut to the burst, then refills at 60/s (one second: 60 more).
    Relay flood;
    flood.SetEnabled(true);
    flood.SetClientMax(8);
    FakeHost h2;
    h2.connected[1] = h2.connected[2] = true;
    Dispatch(flood, h2, 1, { "l4d2vr_voice_hello", "1", "2" });
    Dispatch(flood, h2, 2, { "l4d2vr_voice_hello", "1", "1" });
    for (int i = 0; i < 100; ++i) Dispatch(flood, h2, 1, { "l4d2vr_voice_up", text });
    Check(h2.Count(2, "l4d2vr_voice_rx") == static_cast<int>(Relay::kBurstFrames));
    h2.now += 1000u;
    for (int i = 0; i < 100; ++i) Dispatch(flood, h2, 1, { "l4d2vr_voice_up", text });
    Check(h2.Count(2, "l4d2vr_voice_rx") == static_cast<int>(Relay::kBurstFrames + Relay::kFramesPerSecond));
    // Steady 50 frames/s are never limited.
    Relay steady;
    steady.SetEnabled(true);
    FakeHost h3;
    h3.connected[1] = h3.connected[2] = true;
    Dispatch(steady, h3, 1, { "l4d2vr_voice_hello", "1", "2" });
    Dispatch(steady, h3, 2, { "l4d2vr_voice_hello", "1", "1" });
    for (int i = 0; i < 500; ++i) { h3.now += 20u; Dispatch(steady, h3, 1, { "l4d2vr_voice_up", text }); }
    Check(h3.Count(2, "l4d2vr_voice_rx") == 500);

    // 2.0.10 log: copies delivered.
    int relayedLogs = 0;
    for (const auto& l : h3.logs) relayedLogs += l.find("player 1 Opus voice frames relayed 0 (delivered 0 copies, 0 by the relay rule, rejected 0)") != std::string::npos;
    Check(relayedLogs == 1);
    // 2.0.12: a deliberate mute (the receiver's game mask row hears player 3
    // but not 1) is kept, and logged once with its reason.
    Relay muted;
    muted.SetEnabled(true);
    FakeHost h4;
    h4.connected[1] = h4.connected[2] = h4.connected[3] = true;
    h4.deaf[2][1] = true;
    Dispatch(muted, h4, 1, { "l4d2vr_voice_hello", "1", "3" });
    Dispatch(muted, h4, 2, { "l4d2vr_voice_hello", "1", "3" });
    h4.logs.clear();
    for (int i = 0; i < 3; ++i) { h4.now += 20u; Dispatch(muted, h4, 1, { "l4d2vr_voice_up", text }); }
    Check(h4.Count(2, "l4d2vr_voice_rx") == 0 && muted.Client(1)->blockedMask == PlayerBit(2) && muted.Client(1)->deliveredFrames == 0u);
    int unheardLogs = 0;
    for (const auto& l : h4.logs) unheardLogs += l.find("player 1 Opus voice does not reach player 2: muted by the receiver") != std::string::npos;
    Check(unheardLogs == 1);

    // A talker leaving updates everyone's peers; an opt-out (flags 0) too.
    host.sent.clear();
    relay.Reset(host, 1);
    Check(host.Count(2, "l4d2vr_voice_peers 0 0") == 1 && host.Count(4, "l4d2vr_voice_peers 0 0") == 1);
    Check(Dispatch(relay, host, 2, { "l4d2vr_voice_hello", "1", "3" }));
    Check(host.Count(4, "l4d2vr_voice_peers 2 0") == 1);
    Check(Dispatch(relay, host, 2, { "l4d2vr_voice_hello", "1", "0" }));
    Check(host.Count(4, "l4d2vr_voice_peers 0 0") == 2 && !relay.Client(2)->hello);
    // Bad hellos are ignored.
    host.sent.clear();
    Check(Dispatch(relay, host, 3, { "l4d2vr_voice_hello", "0", "1" }));
    Check(Dispatch(relay, host, 3, { "l4d2vr_voice_hello", "1" }));
    Check(Dispatch(relay, host, 9, { "l4d2vr_voice_hello", "1", "1" }));   // beyond maxclients
    Check(host.sent.empty());

    // 2.0.11 (B28): an opt-out/opt-in hello no longer refills the burst, and
    // hellos are rate limited (1/s, burst 4).
    Relay bypass;
    bypass.SetEnabled(true);
    bypass.SetClientMax(8);
    FakeHost h5;
    h5.connected[1] = h5.connected[2] = true;
    Dispatch(bypass, h5, 2, { "l4d2vr_voice_hello", "1", "1" });
    Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", "2" });
    for (int i = 0; i < 60; ++i) Dispatch(bypass, h5, 1, { "l4d2vr_voice_up", text });
    Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", "0" });
    Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", "2" });
    for (int i = 0; i < 60; ++i) Dispatch(bypass, h5, 1, { "l4d2vr_voice_up", text });
    Check(h5.Count(2, "l4d2vr_voice_rx") == static_cast<int>(Relay::kBurstFrames));
    h5.sent.clear();
    for (int i = 0; i < 20; ++i) Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", i % 2 ? "2" : "3" });
    Check(h5.Count(1, "l4d2vr_voice_ack") <= 2);   // burst already spent above, at most what refilled
    int flagLogs = 0;
    for (const auto& l : h5.logs) flagLogs += l.find("player 1 Opus voice hello") != std::string::npos;
    Check(flagLogs <= static_cast<int>(Relay::kMaxFlagLogs));
    h5.now += 1000u;
    Check(Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", "3" }) && h5.Count(1, "l4d2vr_voice_ack") >= 1);
    // A slot reset (new client) starts fresh.
    bypass.Reset(h5, 1);
    h5.sent.clear();
    Dispatch(bypass, h5, 1, { "l4d2vr_voice_hello", "1", "2" });
    Check(h5.Count(1, "l4d2vr_voice_ack") == 1);

    // S03: one listener receives at most kListenerFramesPerSecond.
    Relay many;
    many.SetEnabled(true);
    many.SetClientMax(16);
    FakeHost h6;
    for (int i = 1; i <= 8; ++i) { h6.connected[i] = true; Dispatch(many, h6, i, { "l4d2vr_voice_hello", "1", i == 8 ? "1" : "2" }); }
    for (int t = 0; t < 200; ++t)   // 7 talkers x 50 frames/s for 4 s
    {
        h6.now += 20u;
        for (int i = 1; i <= 7; ++i) Dispatch(many, h6, i, { "l4d2vr_voice_up", text });
    }
    const int got = h6.Count(8, "l4d2vr_voice_rx");
    Check(got < 1400 && got <= static_cast<int>(Relay::kListenerBurstFrames + 4.0 * Relay::kListenerFramesPerSecond) + 1);
    Check(many.Client(8)->rxDropped > 0u);
    // Five talkers at full rate are never cut.
    Relay five;
    five.SetEnabled(true);
    FakeHost h7;
    for (int i = 1; i <= 6; ++i) { h7.connected[i] = true; Dispatch(five, h7, i, { "l4d2vr_voice_hello", "1", i == 6 ? "1" : "2" }); }
    for (int t = 0; t < 500; ++t)
    {
        h7.now += 20u;
        for (int i = 1; i <= 5; ++i) Dispatch(five, h7, i, { "l4d2vr_voice_up", text });
    }
    Check(h7.Count(6, "l4d2vr_voice_rx") == 2500);

    // B62: a talker that left is pruned and the peers go out again.
    Relay prune;
    prune.SetEnabled(true);
    FakeHost h8;
    h8.connected[1] = h8.connected[2] = true;
    Dispatch(prune, h8, 1, { "l4d2vr_voice_hello", "1", "3" });
    Dispatch(prune, h8, 2, { "l4d2vr_voice_hello", "1", "1" });
    Check(prune.TalkerMask() == PlayerBit(1));
    h8.sent.clear();
    prune.PruneDisconnected(h8);
    Check(h8.sent.empty());                                 // nobody left
    h8.connected[1] = false;
    prune.PruneDisconnected(h8);
    Check(prune.TalkerMask() == 0u && !prune.Client(1)->hello && h8.Count(2, "l4d2vr_voice_peers 0 0") == 1);
}


// ---- 2.0.12 --------------------------------------------------------------------------

// Clumps of 10-50 frames every 0.2-1.0 s (the 2.0.11 reliable relay on Marmot):
// every frame is still decoded, nothing is skipped or overflows.
static void TestJitterClumps()
{
    JitterBuffer jb;
    std::uint32_t rng = 99u;
    const int total = 1500;   // 30 s of speech
    int generated = 0;
    double nextClump = 0.0;
    std::vector<int> pending;
    int decoded = 0;
    for (int tick = 0; tick < 6000; ++tick)
    {
        const double now = tick * 10.0;
        while (generated < total && generated * 20.0 <= now) pending.push_back(generated++);
        if (now >= nextClump && !pending.empty())
        {
            for (int seq : pending)
                jb.Insert(MakeFrame(static_cast<std::uint16_t>(seq), 1, seq == 0 ? kFlagStart : 0, 40), now);
            pending.clear();
            rng = rng * 1664525u + 1013904223u;
            nextClump = now + 200.0 + 20.0 * double((rng >> 16) % 41u);   // 0.2 .. 1.0 s
        }
        if (tick % 2 == 0)
        {
            const JitterBuffer::Output o = jb.Next(now, false);
            if (o.action == JitterBuffer::Action::Decode && !o.discard) ++decoded;
        }
    }
    const JitterBuffer::Stats& st = jb.GetStats();
    if (double(decoded) / st.inserted < 0.98 || st.skipped || st.overflow)
        std::fprintf(stderr, "clumps: inserted %u decoded %d skipped %u overflow %u late %u\n", st.inserted, decoded, st.skipped, st.overflow, st.late);
    Check(st.inserted == static_cast<std::uint32_t>(total));
    Check(double(decoded) / st.inserted >= 0.98);
    Check(st.skipped == 0u && st.overflow == 0u && st.late == 0u);
}

// The unreliable downlink: a lost line, redundant copies and FEC.
static void TestJitterUnreliableLoss()
{
    JitterBuffer jb;
    // Lines of [previous, n, n+1] every 40 ms; the line carrying 10, 11 is lost.
    Playout p;
    for (int line = 0; line < 20; ++line)
    {
        const double now = 50.0 + line * 40.0;
        const int first = line * 2;
        if (line != 5)
        {
            if (first > 0) jb.Insert(MakeFrame(static_cast<std::uint16_t>(first - 1), 1, 0, 30), now);   // redundancy
            jb.Insert(MakeFrame(static_cast<std::uint16_t>(first), 1, first == 0 ? kFlagStart : 0, 30), now);
            jb.Insert(MakeFrame(static_cast<std::uint16_t>(first + 1), 1, 0, 30), now);
        }
        Pull(jb, now, p);
        Pull(jb, now + 20.0, p);
    }
    // 11 came back as the next line's redundant copy, 10 from 11's FEC.
    Check(jb.GetStats().late == 0u && jb.GetStats().concealed == 0u);
    Check(jb.GetStats().fec == 1u);
    Check(jb.GetStats().duplicates >= 15u);
}

static void TestLinkQuality()
{
    Check(EncoderLossPercent(false, 5, 30.0) == 0);
    Check(EncoderLossPercent(true, 5, -1.0) == 5);         // not measured yet
    Check(EncoderLossPercent(true, 5, 2.0) == 5);          // never below the setting
    Check(EncoderLossPercent(true, 5, 12.4) == 12);
    Check(EncoderLossPercent(true, 5, 60.0) == kMaxEncoderLossPercent);
    Check(EncoderLossPercent(true, 30, 10.0) == 30);       // a higher setting is kept
    Check(EncoderLossPercent(true, 0, 0.0) == 1);
    Check(ReceiveLossPercent(10, 1, 1, 0) < 0.0);          // too few frames
    Check(std::fabs(ReceiveLossPercent(90, 5, 8, 3) - 10.0) < 1e-9);   // stalls are not loss
}

static void TestSilenceWatch()
{
    SilenceWatch w;
    Check(w.Update(false, 0.0) == SilenceWatch::Event::None);
    w.OnOpusFrame(1000.0);
    // Opus silent for 25 s, but no game voice from peers either: nothing to say.
    Check(w.Update(true, 26000.0) == SilenceWatch::Event::None);
    w.OnPeerStockVoice(26500.0);
    Check(w.Update(true, 27000.0) == SilenceWatch::Event::Silent && w.Silent());
    Check(w.Update(true, 28000.0) == SilenceWatch::Event::None);   // once
    w.OnOpusFrame(40000.0);
    Check(w.Update(true, 40100.0) == SilenceWatch::Event::Recovered && !w.Silent());
    // Re-activation restarts the count.
    w.Update(false, 50000.0);
    w.OnPeerStockVoice(69000.0);
    Check(w.Update(true, 69500.0) == SilenceWatch::Event::None);   // 19.5 s after the ack
    Check(w.Update(true, 70100.0) == SilenceWatch::Event::Silent);
    // Peer voice that stopped long ago does not count.
    SilenceWatch old;
    old.Update(false, 0.0);
    old.OnPeerStockVoice(1000.0);
    Check(old.Update(true, 30000.0) == SilenceWatch::Event::None);
}

static void TestEchoAndRx()
{
    Check(EchoLine("a; b \"c\"\nd") == "echo a, b c,d");
    Check(EchoLine("[L4D2VR] Voice chat is now open mic. Your choice is kept.").find(';') == std::string::npos);
    Check(!ValidRxArgCount(2) && ValidRxArgCount(3) && ValidRxArgCount(5) && !ValidRxArgCount(6));
}

static void TestNetChannelMessage()
{
    using namespace l4d2vr_netchan;
    std::uint8_t buf[1200];
    const char* text = "l4d2vr_voice_rx 3 AQIDBAUG ABCD\n";
    const int bits = BuildStringCmd(text, buf, sizeof(buf));
    Check(bits == kNetMessageTypeBits + 8 * static_cast<int>(std::strlen(text) + 1));
    Check((buf[0] & 0x3Fu) == kNetStringCmd);                       // type in the low 6 bits
    Check(((buf[0] >> 6) | ((buf[1] & 0x3Fu) << 2)) == 'l');        // then the text, LSB first
    char back[256];
    Check(ParseStringCmd(buf, bits, back, sizeof(back)) && std::strcmp(back, text) == 0);
    std::string big(kMaxStringCmdChars + 1, 'x');
    Check(BuildStringCmd(big.c_str(), buf, sizeof(buf)) == -1);
    std::uint8_t tiny[8];
    Check(BuildStringCmd(text, tiny, sizeof(tiny)) == -1);
    // The code shapes as found in engine_srv.so / engine.dll (2026).
    const std::uint8_t gccSend[] = { 0x55, 0x89, 0xE5, 0x57, 0x56, 0x53, 0x83, 0xEC, 0x1C, 0x8B, 0x5D, 0x08, 0x8B, 0x7D, 0x0C,
        0x8B, 0x75, 0x10, 0x8D, 0x83, 0x98, 0x00, 0x00, 0x00, 0x89, 0x04, 0x24 };
    const std::uint8_t msvcSend[] = { 0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x8D, 0x8E, 0x98, 0x00, 0x00, 0x00, 0xE8, 0xDF, 0xEB, 0x0D };
    const std::uint8_t gccBits[] = { 0x55, 0x89, 0xE5, 0x8B, 0x55, 0x08, 0x8D, 0x42, 0x44, 0x83, 0xC2, 0x20, 0x80, 0x7D, 0x0C, 0x00 };
    const std::uint8_t msvcBits[] = { 0x55, 0x8B, 0xEC, 0x80, 0x7D, 0x08, 0x00, 0x74, 0x07, 0x8B, 0x41, 0x2C, 0x5D, 0xC2, 0x04, 0x00 };
    const std::uint8_t gccInfo[] = { 0x55, 0x31, 0xC0, 0x89, 0xE5, 0x8B, 0x55, 0x0C, 0x85, 0xD2, 0x7E, 0x08 };
    const std::uint8_t msvcInfo[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x83, 0xF8, 0x01, 0x7C, 0x1C };
    Check(GccSendDataCode(gccSend, sizeof(gccSend)) && !MsvcSendDataCode(gccSend, sizeof(gccSend)));
    Check(MsvcSendDataCode(msvcSend, sizeof(msvcSend)) && !GccSendDataCode(msvcSend, sizeof(msvcSend)));
    Check(GccNumBitsWrittenCode(gccBits, sizeof(gccBits)) && MsvcNumBitsWrittenCode(msvcBits, sizeof(msvcBits)));
    Check(GccGetPlayerNetInfoCode(gccInfo, sizeof(gccInfo)) && MsvcGetPlayerNetInfoCode(msvcInfo, sizeof(msvcInfo)));
    Check(!GccSendDataCode(gccSend, 10));   // too short to tell
    const BfWrite32 w = MakeBfWrite(0x1000u, 1200, bits);
    Check(w.curBit == bits && w.dataBits == 9600 && !w.overflow);
}

namespace
{
    // A host with teams, alltalk and an unreliable channel (2.0.12).
    struct RuleHost final : l4d2vr_voice_server::RelayHost
    {
        std::map<int, std::vector<std::string>> reliable, unreliable;
        bool connected[kMaxPlayers + 1]{};
        bool stock[kMaxPlayers + 1][kMaxPlayers + 1]{};   // [receiver][sender]
        int team[kMaxPlayers + 1];
        int allTalk = 0;
        bool unreliableOk[kMaxPlayers + 1]{};
        bool unreliableFails = false;
        int pending[kMaxPlayers + 1]{};
        bool trackStream = false;                  // model the unreliable stream (emptied by Datagram())
        int stream[kMaxPlayers + 1]{};
        std::uint64_t now = 1000u;
        std::vector<std::string> logs;
        RuleHost() { for (int& t : team) t = l4d2vr_voice_server::kTeamUnknown; }
        bool Connected(int i) const override { return i >= 1 && i <= kMaxPlayers && connected[i]; }
        void Send(int i, const char* text) override { reliable[i].push_back(text); }
        bool CanHear(int r, int s) const override { return stock[r][s]; }
        std::uint64_t NowMs() const override { return now; }
        void Log(const char* line) override { logs.push_back(line); }
        bool SendUnreliable(int i, const char* text) override
        {
            if (!unreliableOk[i] || unreliableFails) return false;
            unreliable[i].push_back(text);
            stream[i] += static_cast<int>(std::strlen(text)) + 2;
            return true;
        }
        int PendingUnreliableBytes(int i) const override { return trackStream ? stream[i] : -1; }
        void Datagram(int i) { stream[i] = 0; }
        bool UnreliableAvailable(int i) override { return unreliableOk[i]; }
        int PendingReliableBytes(int i) const override { return pending[i]; }
        int Team(int i) const override { return team[i]; }
        int AllTalk() const override { return allTalk; }
        void Survivors(std::initializer_list<int> ids) { for (int i : ids) { connected[i] = true; team[i] = l4d2vr_voice_server::kTeamSurvivor; } }
        int Count(const std::map<int, std::vector<std::string>>& m, int i, const char* prefix) const
        {
            auto it = m.find(i);
            if (it == m.end()) return 0;
            int n = 0;
            for (const auto& t : it->second) n += t.rfind(prefix, 0) == 0;
            return n;
        }
        int Logged(const char* what) const
        {
            int n = 0;
            for (const auto& l : logs) n += l.find(what) != std::string::npos;
            return n;
        }
    };

    bool Run(l4d2vr_voice_server::Relay& relay, RuleHost& host, int index, std::vector<std::string> args)
    {
        std::vector<const char*> argv;
        for (const auto& a : args) argv.push_back(a.c_str());
        return relay.ClientCommand(host, index, static_cast<int>(argv.size()), argv.data());
    }

    std::string FrameText(std::uint16_t seq, int size = 50)
    {
        char text[kMaxFrameTextChars + 1] = {};
        Check(EncodeFrameText(MakeFrame(seq, 1, seq == 0 ? kFlagStart : 0, size), text, sizeof(text)));
        return text;
    }
}

// 1a: who hears whom.
static void TestRelayRules()
{
    using namespace l4d2vr_voice_server;
    // (a) The game's mask is all false (VModEnable never answered), same team: delivered.
    {
        RuleHost h;
        h.Survivors({ 1, 2, 3, 4 });   // 3, 4: survivor bots
        Relay relay;
        relay.SetEnabled(true);
        Run(relay, h, 1, { "l4d2vr_voice_hello", "1", "2" });
        Run(relay, h, 2, { "l4d2vr_voice_hello", "1", "1" });
        Check(relay.Evaluate(h, 2, 1) == Hearing::OwnRule);
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(0) });
        Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx 1 ") == 1);
        Check(relay.Client(1)->ownRuleCopies == 1u && relay.Client(1)->blockedMask == 0u);
    }
    // (b) The receiver's row hears the bot 3 but not 1: a mute, kept.
    {
        RuleHost h;
        h.Survivors({ 1, 2, 3 });
        h.stock[2][3] = true;
        Relay relay;
        relay.SetEnabled(true);
        Run(relay, h, 1, { "l4d2vr_voice_hello", "1", "2" });
        Run(relay, h, 2, { "l4d2vr_voice_hello", "1", "1" });
        Check(relay.Evaluate(h, 2, 1) == Hearing::Muted);
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(0) });
        Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx") == 0);
        Check(h.Logged("does not reach player 2: muted by the receiver") == 1);
        Check(h.Logged("receiver's mask row 4 0") == 1);   // the raw row: player 3
        // The stock bit itself always wins.
        h.stock[2][1] = true;
        Check(relay.Evaluate(h, 2, 1) == Hearing::Stock);
    }
    // (c) Teams: other team without alltalk is not heard, with alltalk it is;
    // a spectator (idle player) hears everyone.
    {
        RuleHost h;
        h.Survivors({ 1, 2 });
        h.connected[5] = true;
        h.team[5] = kTeamInfected;
        h.connected[6] = true;
        h.team[6] = kTeamSpectator;
        Relay relay;
        relay.SetEnabled(true);
        for (int i : { 1, 2, 5, 6 }) Run(relay, h, i, { "l4d2vr_voice_hello", "1", "3" });
        Check(relay.Evaluate(h, 5, 1) == Hearing::OtherTeam);
        Check(relay.Evaluate(h, 6, 1) == Hearing::OwnRule);
        Check(relay.Evaluate(h, 1, 6) == Hearing::OtherTeam);   // a spectator talking is not heard by survivors
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(0) });
        Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx") == 1 && h.Count(h.reliable, 6, "l4d2vr_voice_rx") == 1);
        Check(h.Count(h.reliable, 5, "l4d2vr_voice_rx") == 0);
        Check(h.Logged("does not reach player 5: other team") == 1);
        h.allTalk = 1;
        h.now += Relay::kRuleCacheMs;   // the rule inputs refresh once a second
        Check(relay.Evaluate(h, 5, 1) == Hearing::OwnRule);
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(1) });
        Check(h.Count(h.reliable, 5, "l4d2vr_voice_rx") == 1);
        Check(h.Logged("reaches player 5 again") == 1);
        // Unknown teams (host cannot read them): the row decides.
        Check(DecideHearing(false, kTeamUnknown, kTeamSurvivor, 0, false) == Hearing::OwnRule);
        Check(DecideHearing(false, kTeamUnknown, kTeamSurvivor, 0, true) == Hearing::Muted);
        Check(DecideHearing(false, kTeamSurvivor, kTeamInfected, -1, false) == Hearing::OtherTeam);
        Check(DecideHearing(true, kTeamSurvivor, kTeamInfected, 0, true) == Hearing::Stock);
    }
    // (d) An outage is logged once when it starts, every 30 s while it lasts,
    // and once when it ends.
    {
        RuleHost h;
        h.Survivors({ 1, 2 });
        h.connected[3] = true;
        h.team[3] = kTeamSurvivor;
        h.stock[2][3] = true;   // 2's row is in use and leaves 1 out
        Relay relay;
        relay.SetEnabled(true);
        Run(relay, h, 1, { "l4d2vr_voice_hello", "1", "2" });
        Run(relay, h, 2, { "l4d2vr_voice_hello", "1", "1" });
        for (int i = 0; i < 3100; ++i) { h.now += 20u; Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(static_cast<std::uint16_t>(i)) }); }
        Check(h.Logged("player 1 Opus voice does not reach player 2") == 3);   // the start + two 30 s repeats
        Check(h.Logged("still no Opus listener may hear this player") == 2);
        h.stock[2][1] = true;
        h.now += Relay::kRuleCacheMs;
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(4000) });
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(4001) });
        Check(h.Logged("player 1 Opus voice reaches player 2 again") == 1);
        Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx") == 2);
    }
    // Rejects are summed per 30 s (1b.5), the burst is two seconds.
    {
        RuleHost h;
        h.Survivors({ 1, 2 });
        Relay relay;
        relay.SetEnabled(true);
        Run(relay, h, 1, { "l4d2vr_voice_hello", "1", "2" });
        Run(relay, h, 2, { "l4d2vr_voice_hello", "1", "1" });
        for (int i = 0; i < 150; ++i) Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(static_cast<std::uint16_t>(i)) });
        Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx") == static_cast<int>(Relay::kBurstFrames) && Relay::kBurstFrames == 100.0);
        h.now += 31000u;
        Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(200) });
        Check(h.Logged("50 frame(s) rejected in the last") == 1);
    }
}

// 1b/1e: protocol 2 (packed lines in the unreliable stream), protocol 1 with
// the reliable backlog cap, and the negotiation between them.
static void TestRelayTransport()
{
    using namespace l4d2vr_voice_server;
    RuleHost h;
    h.Survivors({ 1, 2, 3, 4 });
    h.unreliableOk[2] = true;    // 2.0.12 client, channel found
    h.unreliableOk[3] = false;   // 2.0.12 client, no channel (fallback)
    Relay relay;
    relay.SetEnabled(true);
    relay.SetClientMax(8);
    Run(relay, h, 1, { "l4d2vr_voice_hello", "2", "2" });
    Run(relay, h, 2, { "l4d2vr_voice_hello", "2", "1" });
    Run(relay, h, 3, { "l4d2vr_voice_hello", "2", "1" });
    Run(relay, h, 4, { "l4d2vr_voice_hello", "1", "1" });   // 2.0.11 client
    Check(h.Count(h.reliable, 2, "l4d2vr_voice_ack 2") == 1);
    Check(h.Count(h.reliable, 3, "l4d2vr_voice_ack 1") == 1);
    Check(h.Count(h.reliable, 4, "l4d2vr_voice_ack 1") == 1);
    Check(relay.Client(2)->unreliable && !relay.Client(3)->unreliable && !relay.Client(4)->unreliable);
    Check(h.Logged("downlink packed, unreliable stream") == 1 && h.Logged("downlink reliable (unreliable channel unavailable)") == 2 &&   // players 1 and 3
        h.Logged("downlink reliable (protocol 1 client)") >= 1);

    // Two frames in one server frame: protocol 1 listeners get one command
    // each at once, protocol 2 one packed line at the flush.
    const std::string f0 = FrameText(0), f1 = FrameText(1), f2 = FrameText(2), f3 = FrameText(3);
    Run(relay, h, 1, { "l4d2vr_voice_up", f0 });
    h.now += 10u;
    Run(relay, h, 1, { "l4d2vr_voice_up", f1 });
    Check(h.Count(h.reliable, 3, "l4d2vr_voice_rx 1 ") == 2 && h.Count(h.reliable, 4, "l4d2vr_voice_rx 1 ") == 2);
    Check(h.unreliable[2].empty() && h.Count(h.reliable, 2, "l4d2vr_voice_rx") == 0);
    relay.Flush(h);
    Check(h.unreliable[2] == std::vector<std::string>{ "l4d2vr_voice_rx 1 " + f0 + " " + f1 + "\n" });
    relay.Flush(h);   // nothing queued
    Check(h.unreliable[2].size() == 1u);
    // The next flush repeats the previous frame (redundancy) when it fits.
    h.now += 30u;
    Run(relay, h, 1, { "l4d2vr_voice_up", f2 });
    relay.Flush(h);
    Check(h.unreliable[2].back() == "l4d2vr_voice_rx 1 " + f1 + " " + f2 + "\n");
    Check(relay.Client(1)->redundantCopies == 1u);
    // ... not while the previous line still waits for the same datagram
    // (the server ticks faster than the client takes packets).
    h.trackStream = true;
    h.Datagram(2);
    h.now += 20u;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(40) });
    relay.Flush(h);
    Check(h.unreliable[2].back() == "l4d2vr_voice_rx 1 " + f2 + " " + FrameText(40) + "\n");
    h.now += 20u;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(41) });
    relay.Flush(h);   // no datagram in between: no copy of 40
    Check(h.unreliable[2].back() == "l4d2vr_voice_rx 1 " + FrameText(41) + "\n");
    h.Datagram(2);
    h.now += 20u;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(42) });
    relay.Flush(h);   // a datagram went out: 41 rides along again
    Check(h.unreliable[2].back() == "l4d2vr_voice_rx 1 " + FrameText(41) + " " + FrameText(42) + "\n");
    h.trackStream = false;
    // ... not after a pause (the copy is older than kRedundancyMaxAgeMs).
    h.now += 500u;
    Run(relay, h, 1, { "l4d2vr_voice_up", f3 });
    relay.Flush(h);
    Check(h.unreliable[2].back() == "l4d2vr_voice_rx 1 " + f3 + "\n");
    // A host that does not flush: the command path sends what waited kMaxQueueMs.
    h.now += 20u;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(4) });
    const std::size_t lines = h.unreliable[2].size();
    h.now += Relay::kMaxQueueMs;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(5) });
    Check(h.unreliable[2].size() == lines + 1u);
    // Every line stays below the tokenizer limit and holds at most 3 frames.
    for (int i = 0; i < 9; ++i) Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(static_cast<std::uint16_t>(10 + i), kMaxOpusBytes) });
    relay.Flush(h);
    for (const std::string& line : h.unreliable[2])
    {
        Check(line.size() < static_cast<std::size_t>(kMaxRxLineChars));
        int frames = 0;
        for (char c : line) frames += c == ' ';
        Check(frames - 1 >= 1 && frames - 1 <= kMaxRxFramesPerCommand);
    }
    // The per-flush budget: at most kMaxUnreliableBytesPerFlush to one listener.
    {
        RuleHost b;
        b.Survivors({ 1, 2, 3, 4, 5, 6, 7 });
        b.unreliableOk[7] = true;
        Relay many;
        many.SetEnabled(true);
        for (int i = 1; i <= 6; ++i) Run(many, b, i, { "l4d2vr_voice_hello", "2", "2" });
        Run(many, b, 7, { "l4d2vr_voice_hello", "2", "1" });
        for (int i = 1; i <= 6; ++i)
            for (int k = 0; k < 2; ++k) Run(many, b, i, { "l4d2vr_voice_up", FrameText(static_cast<std::uint16_t>(k), kMaxOpusBytes) });
        many.Flush(b);
        std::size_t bytes = 0;
        for (const std::string& line : b.unreliable[7]) bytes += line.size() + 2;
        Check(bytes <= static_cast<std::size_t>(Relay::kMaxUnreliableBytesPerFlush) && !b.unreliable[7].empty());
        Check(many.Client(7)->rxDropped > 0u);
    }
    // The channel fails: the frames go reliably instead (one per command).
    h.unreliableFails = true;
    const int before = h.Count(h.reliable, 2, "l4d2vr_voice_rx 1 ");
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(30) });
    relay.Flush(h);
    Check(h.Count(h.reliable, 2, "l4d2vr_voice_rx 1 ") == before + 1);
    Check(h.Logged("unreliable send failed, frames go reliably") == 1);
    // 1e: protocol 1 listeners: nothing is added while their reliable stream
    // already holds kMaxReliableBacklogBytes.
    h.pending[4] = Relay::kMaxReliableBacklogBytes;
    const int queued4 = h.Count(h.reliable, 4, "l4d2vr_voice_rx");
    h.now += 1000u;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(31) });
    Check(h.Count(h.reliable, 4, "l4d2vr_voice_rx") == queued4 && relay.Client(4)->backlogDropped == 1u);
    Check(h.Logged("reliable stream backed up") == 1);
    h.pending[4] = 200;
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(32) });
    Check(h.Count(h.reliable, 4, "l4d2vr_voice_rx") == queued4 + 1);
    // 2.0.16: a frame queued for a listener whose slot changed hands (or that
    // opted out) before the flush goes to nobody: the new client said no hello.
    h.unreliableFails = false;
    h.now += 1000u;
    relay.Flush(h);
    h.unreliable[2].clear();
    h.reliable[2].clear();
    Run(relay, h, 1, { "l4d2vr_voice_up", FrameText(40) });
    relay.Reset(h, 2);
    relay.Flush(h);
    Check(h.unreliable[2].empty() && h.Count(h.reliable, 2, "l4d2vr_voice_rx") == 0);
}

int main()
{
    TestBase64();
    TestFrames();
    TestSettings();
    TestGameVoiceSettings();
    TestStockVoiceGate();
    TestVrVoiceDefaultsState();
    TestVad();
    TestVadQuietSpeech();
    TestVadNoise();
    TestGameMicSensitivity();
    TestMicAgc();
    TestTransmitter();
    TestJitterSteady();
    TestJitterLoss();
    TestJitterOrderAndDuplicates();
    TestJitterBurstAndGap();
    TestJitterStall();
    TestJitterTalkspurts();
    TestNegotiation();
    TestCapturePolicy();
    TestOutputHealth();
    TestSpatial();
    TestAgcAndLimit();
    TestTone();
    TestRelay();
    TestJitterClumps();
    TestJitterUnreliableLoss();
    TestLinkQuality();
    TestSilenceWatch();
    TestEchoAndRx();
    TestNetChannelMessage();
    TestRelayRules();
    TestRelayTransport();
    std::printf("vr_opus_voice_tests: %d checks passed\n", g_Checks);
    return 0;
}
