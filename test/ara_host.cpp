// DEAD AIR - ARA HOST TEST
// A tiny ARA host: loads the built Dead Air VST3, applies it to a clip (an in-memory guitar take with amp hum
// and hiss), lets it read the take, then plays the clip through it and checks: the noise is gone from the very
// first gap (it learned the noise from the whole take), the notes come through untouched and on time (no
// latency), and jumping into the middle of a note plays it, not silence. This is what Studio Pro does when
// you drag Dead Air onto a clip, minus the screen.
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_events/juce_events.h>
#include <ARA_API/ARAInterface.h>
#include <ARA_Library/Dispatch/ARAHostDispatch.h>
#include <cstdio>
#include <random>

using namespace juce;

static int failures = 0;
static void check (bool ok, const String& what) { std::printf ("[%s] %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8()); if (! ok) ++failures; }

static constexpr double SR = 48000.0;
static constexpr int kSeconds = 20;
// the take: chugs of 0.4 s (stopped dead, like a palm mute) every 0.75 s from 0.3 s, a quiet stretch of 3 s
// in the middle, and amp hum + hiss under everything
struct Note { int start, end; };
static std::vector<Note> makeNotes()
{
    std::vector<Note> v;
    for (double t = 0.3; t + 0.4 < kSeconds - 0.5; t += 0.75)
    {
        if (t > 9.0 && t < 12.0) continue;
        v.push_back ({ (int) (t * SR), (int) ((t + 0.4) * SR) });
    }
    return v;
}
static AudioBuffer<float> makeTake (const std::vector<Note>& notes)
{
    AudioBuffer<float> b (1, (int) (kSeconds * SR));
    std::mt19937 rng (7); std::normal_distribution<float> nd (0, 1);
    for (int i = 0; i < b.getNumSamples(); ++i)
    {
        const double t = i / SR;
        const double hum = 0.0012 * std::sin (6.283185307179586 * 60.0 * t) + 0.0008 * std::sin (6.283185307179586 * 180.0 * t + 1.0)
                         + 0.0005 * std::sin (6.283185307179586 * 300.0 * t + 2.0);
        b.setSample (0, i, (float) (hum + 0.0008 * nd (rng)));
    }
    for (auto& n : notes)
        for (int i = n.start; i < n.end; ++i)
        {
            const double t = (i - n.start) / SR;
            const double x = std::sin (6.283185307179586 * 82.41 * t) + 0.6 * std::sin (6.283185307179586 * 164.8 * t) + 0.4 * std::sin (6.283185307179586 * 247.2 * t);
            b.addSample (0, i, (float) (0.12 * x * std::exp (-1.5 * t)));
        }
    return b;
}

struct MemorySource
{
    AudioBuffer<float> audio;
    std::unique_ptr<ARAHostModel::AudioSource> source;
    using Converter = ARAHostModel::ConversionFunctions<MemorySource*, ARA::ARAAudioSourceHostRef>;
    bool read (float* const* buffers, int64 start, int64 n)
    {
        for (int c = 0; c < audio.getNumChannels(); ++c)
            for (int64 i = 0; i < n; ++i)
                buffers[c][i] = (start + i >= 0 && start + i < audio.getNumSamples()) ? audio.getSample (c, (int) (start + i)) : 0.0f;
        return true;
    }
};

class AudioAccess final : public ARA::Host::AudioAccessControllerInterface
{
public:
    struct Reader { ARA::ARAAudioSourceHostRef src; };
    using RC = ARAHostModel::ConversionFunctions<Reader*, ARA::ARAAudioReaderHostRef>;
    ARA::ARAAudioReaderHostRef createAudioReaderForSource (ARA::ARAAudioSourceHostRef s, bool use64) noexcept override
    {
        if (use64) return nullptr;
        auto r = std::make_unique<Reader> (Reader { s });
        auto ref = RC::toHostRef (r.get());
        const std::lock_guard<std::mutex> l (lock);
        readers.emplace (r.get(), std::move (r));
        return ref;
    }
    bool readAudioSamples (ARA::ARAAudioReaderHostRef r, ARA::ARASamplePosition pos, ARA::ARASampleCount n, void* const* buffers) noexcept override
    {
        ++reads;
        return MemorySource::Converter::fromHostRef (RC::fromHostRef (r)->src)->read (reinterpret_cast<float* const*> (buffers), pos, n);
    }
    void destroyAudioReader (ARA::ARAAudioReaderHostRef r) noexcept override { const std::lock_guard<std::mutex> l (lock); readers.erase (RC::fromHostRef (r)); }
    std::atomic<int> reads { 0 };
private:
    std::mutex lock;
    std::map<Reader*, std::unique_ptr<Reader>> readers;
};

class Archiving final : public ARA::Host::ArchivingControllerInterface
{
public:
    ARA::ARASize getArchiveSize (ARA::ARAArchiveReaderHostRef) noexcept override { return 0; }
    bool readBytesFromArchive (ARA::ARAArchiveReaderHostRef, ARA::ARASize, ARA::ARASize, ARA::ARAByte*) noexcept override { return false; }
    bool writeBytesToArchive (ARA::ARAArchiveWriterHostRef, ARA::ARASize, ARA::ARASize, const ARA::ARAByte*) noexcept override { return true; }
    void notifyDocumentArchivingProgress (float) noexcept override {}
    void notifyDocumentUnarchivingProgress (float) noexcept override {}
    ARA::ARAPersistentID getDocumentArchiveID (ARA::ARAArchiveReaderHostRef) noexcept override { return nullptr; }
};

class ModelUpdates final : public ARA::Host::ModelUpdateControllerInterface
{
public:
    void notifyAudioSourceAnalysisProgress (ARA::ARAAudioSourceHostRef, ARA::ARAAnalysisProgressState state, float) noexcept override
    {
        if (state == ARA::kARAAnalysisProgressStarted) started = true;
        if (state == ARA::kARAAnalysisProgressCompleted) completed = true;
    }
    void notifyAudioSourceContentChanged (ARA::ARAAudioSourceHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes) noexcept override {}
    void notifyAudioModificationContentChanged (ARA::ARAAudioModificationHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes) noexcept override {}
    void notifyPlaybackRegionContentChanged (ARA::ARAPlaybackRegionHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes scopes) noexcept override
    {
        if (scopes.affectSamples()) regionChanged = true;
    }
    void notifyDocumentDataChanged() noexcept override {}
    bool started = false, completed = false, regionChanged = false;
};

class Playback final : public ARA::Host::PlaybackControllerInterface
{
public:
    void requestStartPlayback() noexcept override {}
    void requestStopPlayback() noexcept override {}
    void requestSetPlaybackPosition (ARA::ARATimePosition) noexcept override {}
    void requestSetCycleRange (ARA::ARATimePosition, ARA::ARATimeDuration) noexcept override {}
    void requestEnableCycle (bool) noexcept override {}
};

struct Head final : AudioPlayHead
{
    Optional<PositionInfo> getPosition() const override { PositionInfo p; p.setTimeInSamples (pos); p.setIsPlaying (true); p.setTimeInSeconds ((double) pos / SR); return p; }
    int64 pos = 0;
};

static float rmsDb (const AudioBuffer<float>& b, int a, int e)
{
    double s = 0; for (int i = a; i < e; ++i) s += (double) b.getSample (0, i) * b.getSample (0, i);
    return 10.0f * std::log10 ((float) (s / (e - a)) + 1.0e-12f);
}

int main (int argc, char** argv)
{
    std::setvbuf (stdout, nullptr, _IONBF, 0);
    ScopedJuceInitialiser_GUI init;
    if (argc < 2) { std::printf ("usage: DeadAirARAHost /path/to/Dead\\ Air.vst3\n"); return 2; }

    VST3PluginFormat fmt;
    OwnedArray<PluginDescription> descs;
    fmt.findAllTypesForFile (descs, String (argv[1]));
    check (! descs.isEmpty(), "found Dead Air in " + String (argv[1]));
    if (descs.isEmpty()) return 1;
    check (descs[0]->hasARAExtension, "Dead Air says it has an ARA extension");

    String err;
    auto plugin = fmt.createInstanceFromDescription (*descs[0], SR, 512, err);
    check (plugin != nullptr, "loaded (" + err + ")");
    if (plugin == nullptr) return 1;

    ARAFactoryWrapper factory;
    bool gotFactory = false;
    createARAFactoryAsync (*plugin, [&] (ARAFactoryWrapper f) { factory = std::move (f); gotFactory = true; });
    for (int i = 0; i < 100 && ! gotFactory; ++i) MessageManager::getInstance()->runDispatchLoopUntil (20);
    check (factory.get() != nullptr, "got its ARA factory");
    if (factory.get() == nullptr) return 1;

    auto audioAccess = std::make_unique<AudioAccess>();
    auto* access = audioAccess.get();
    auto modelUpdates = std::make_unique<ModelUpdates>();
    auto* updates = modelUpdates.get();
    auto doc = ARAHostDocumentController::create (factory, "Dead Air ARA test", std::move (audioAccess), std::make_unique<Archiving>(),
                                                  nullptr, std::move (modelUpdates), std::make_unique<Playback>());
    check (doc != nullptr, "ARA document created");
    if (doc == nullptr) return 1;
    auto& dc = doc->getDocumentController();

    const auto notes = makeNotes();
    MemorySource take;
    take.audio = makeTake (notes);

    std::unique_ptr<ARAHostModel::MusicalContext> ctx;
    std::unique_ptr<ARAHostModel::RegionSequence> seq;
    std::unique_ptr<ARAHostModel::AudioModification> mod;
    std::unique_ptr<ARAHostModel::PlaybackRegion> region;
    {
        const ARAEditGuard edit (dc);
        auto cp = ARAHostModel::MusicalContext::getEmptyProperties(); cp.name = "song"; cp.orderIndex = 0;
        ctx = std::make_unique<ARAHostModel::MusicalContext> (nullptr, dc, cp);
        auto sp = ARAHostModel::RegionSequence::getEmptyProperties(); sp.name = "Rhythm Gtr L"; sp.orderIndex = 0; sp.musicalContextRef = ctx->getPluginRef();
        seq = std::make_unique<ARAHostModel::RegionSequence> (nullptr, dc, sp);
        auto ap = ARAHostModel::AudioSource::getEmptyProperties();
        ap.name = "take"; ap.persistentID = "take"; ap.sampleCount = take.audio.getNumSamples(); ap.sampleRate = SR; ap.channelCount = 1; ap.merits64BitSamples = false;
        take.source = std::make_unique<ARAHostModel::AudioSource> (MemorySource::Converter::toHostRef (&take), dc, ap);
        auto mp = ARAHostModel::AudioModification::getEmptyProperties(); mp.persistentID = "mod";
        mod = std::make_unique<ARAHostModel::AudioModification> (nullptr, dc, *take.source, mp);
        auto rp = ARAHostModel::PlaybackRegion::getEmptyProperties();
        rp.transformationFlags = ARA::kARAPlaybackTransformationNoChanges;
        rp.startInModificationTime = 0.0; rp.durationInModificationTime = kSeconds; rp.startInPlaybackTime = 0.0; rp.durationInPlaybackTime = kSeconds;
        rp.musicalContextRef = ctx->getPluginRef(); rp.regionSequenceRef = seq->getPluginRef();
        region = std::make_unique<ARAHostModel::PlaybackRegion> (nullptr, dc, *mod, rp);
    }

    auto ext = doc->bindDocumentToPluginInstance (*plugin, ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole,
                                                  ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole);
    check (ext.isValid(), "Dead Air bound to the document (applied to the clip)");
    auto renderer = ext.getPlaybackRendererInterface();
    renderer.add (*region);

    Head head;
    plugin->setPlayHead (&head);
    plugin->setPlayConfigDetails (1, 1, SR, 512);
    plugin->setNonRealtime (true);   // render like an export (a DAW playing in real time reads ahead instead)
    plugin->prepareToPlay (SR, 512);
    check (plugin->getLatencySamples() == 0, "on the clip: no latency (" + String (plugin->getLatencySamples()) + " samples)");

    {
        const ARAEditGuard edit (dc);
        take.source->enableAudioSourceSamplesAccess (true);
    }
    const auto t0 = Time::getMillisecondCounterHiRes();
    for (int i = 0; i < 600 && ! updates->completed; ++i) { MessageManager::getInstance()->runDispatchLoopUntil (10); dc.notifyModelUpdates(); }
    for (int i = 0; i < 20; ++i) { MessageManager::getInstance()->runDispatchLoopUntil (10); dc.notifyModelUpdates(); }
    check (updates->started && updates->completed, String::formatted ("it reads the whole take without playing it (%.0f ms, %d reads)", Time::getMillisecondCounterHiRes() - t0, access->reads.load()));
    check (updates->regionChanged, "and tells the DAW the clip's sound changed");

    AudioBuffer<float> out (1, take.audio.getNumSamples()), block (1, 512);
    MidiBuffer midi;
    auto render = [&] (int from, int to, AudioBuffer<float>& dst)
    {
        for (int pos = from; pos < to; pos += 512)
        {
            const int n = jmin (512, to - pos);
            block.setSize (1, n, false, false, true);
            block.clear();
            head.pos = pos;
            plugin->processBlock (block, midi);
            dst.copyFrom (0, pos, block, 0, 0, n);
        }
    };
    out.clear();
    render (0, out.getNumSamples(), out);

    const float noiseIn = rmsDb (take.audio, (int) (9.8 * SR), (int) (11.5 * SR));
    const float firstGap = rmsDb (out, notes[0].end + (int) (0.05 * SR), notes[1].start - (int) (0.02 * SR));
    const float before = rmsDb (out, (int) (0.01 * SR), notes[0].start - (int) (0.01 * SR));
    const float midGap = rmsDb (out, (int) (9.8 * SR), (int) (11.5 * SR));
    check (firstGap < noiseIn - 30.0f && before < noiseIn - 30.0f,
           String::formatted ("the hum is gone from the very start: before the first note %.1f dB, first gap %.1f dB (the noise is %.1f dB)", before, firstGap, noiseIn));
    check (midGap < noiseIn - 30.0f, String::formatted ("and from the quiet stretch (%.1f dB)", midGap));

    // notes untouched and on time: inside a note the output is the take, sample for sample
    auto residual = [&] (const AudioBuffer<float>& b, const Note& nt)
    {
        double res = 0, sig = 0;
        for (int i = nt.start + (int) (0.02 * SR); i < nt.end - (int) (0.05 * SR); ++i)
        { const double e = b.getSample (0, i) - take.audio.getSample (0, i); res += e * e; sig += (double) take.audio.getSample (0, i) * take.audio.getSample (0, i); }
        return res / jmax (1e-12, sig);
    };
    double worst = 0;
    for (auto& nt : notes) worst = jmax (worst, residual (out, nt));
    check (worst < 1.0e-4, String::formatted ("the notes come through untouched and on time, the first one too (worst %.5f%% left over)", 100.0 * worst));

    // a jump into the middle of a note (a seek, a loop): it plays the note, not silence
    {
        const auto& nt = notes[6];
        const int from = nt.start + (int) (0.1 * SR);
        AudioBuffer<float> seek (1, take.audio.getNumSamples());
        seek.clear();
        render (from, nt.end + (int) (0.2 * SR), seek);
        double res = 0, sig = 0;
        for (int i = from; i < nt.end - (int) (0.05 * SR); ++i)
        { const double e = seek.getSample (0, i) - take.audio.getSample (0, i); res += e * e; sig += (double) take.audio.getSample (0, i) * take.audio.getSample (0, i); }
        check (res < 1.0e-4 * sig, String::formatted ("jumping into the middle of a note plays it from the first sample (%.5f%% left over)", 100.0 * res / jmax (1e-12, sig)));
    }

    // HEAR REMOVED: the clip plays only what is taken away (the noise in the gaps, nothing of the notes)
    {
        AudioProcessorParameter* listen = nullptr;
        for (auto* prm : plugin->getParameters()) if (prm->getName (32) == "Hear Removed") listen = prm;
        check (listen != nullptr, "found HEAR REMOVED");
        if (listen != nullptr)
        {
            listen->setValueNotifyingHost (1.0f);
            AudioBuffer<float> rem (1, take.audio.getNumSamples()); rem.clear();
            render ((int) (9.5 * SR), (int) (12.5 * SR), rem);
            const float gapRem = rmsDb (rem, (int) (9.8 * SR), (int) (11.5 * SR));
            const auto& nt = notes[13];   // the first note after the quiet stretch
            const float noteRem = rmsDb (rem, nt.start + (int) (0.02 * SR), nt.end - (int) (0.05 * SR)), noteIn = rmsDb (take.audio, nt.start + (int) (0.02 * SR), nt.end - (int) (0.05 * SR));
            check (std::abs (gapRem - noiseIn) < 1.0f && noteRem < noteIn - 40.0f,
                   String::formatted ("HEAR REMOVED: the gap plays the noise (%.1f dB, it is %.1f) and the note is gone (%.1f dB)", gapRem, noiseIn, noteRem));
            listen->setValueNotifyingHost (0.0f);
        }
    }

    // playing in real time, when the DAW lets Dead Air read the clip only after playback was prepared:
    // the clip must not start silent
    {
        plugin->releaseResources();
        { const ARAEditGuard edit (dc); take.source->enableAudioSourceSamplesAccess (false); }
        plugin->setNonRealtime (false);
        plugin->prepareToPlay (SR, 512);
        Thread::sleep (300);
        { const ARAEditGuard edit (dc); take.source->enableAudioSourceSamplesAccess (true); }
        for (int i = 0; i < 5; ++i) { MessageManager::getInstance()->runDispatchLoopUntil (10); dc.notifyModelUpdates(); }
        AudioBuffer<float> rt (1, (int) (3 * SR));
        rt.clear();
        for (int pos = 0; pos + 512 <= rt.getNumSamples(); pos += 512)
        {
            block.setSize (1, 512, false, false, true); block.clear(); head.pos = pos;
            plugin->processBlock (block, midi);
            rt.copyFrom (0, pos, block, 0, 0, 512);
            Thread::sleep (10);
            MessageManager::getInstance()->runDispatchLoopUntil (1);
        }
        int silent = 0, count = 0;
        for (auto& nt : notes)
        {
            if (nt.start < (int) (0.5 * SR) || nt.end > (int) (2.9 * SR)) continue;
            ++count;
            if (rmsDb (rt, nt.start + 2000, nt.end - 2000) < -60.0f) ++silent;
        }
        check (count > 0 && silent == 0, String::formatted ("real-time playback when the DAW allows reading only after it prepared playback: the first notes play (%d of %d silent)", silent, count));
        plugin->releaseResources();
        plugin->setNonRealtime (true);
        plugin->prepareToPlay (SR, 512);
    }

    // a second take, removed while Dead Air is still reading it
    {
        MemorySource t2;
        t2.audio.makeCopyOf (take.audio);
        auto ap = ARAHostModel::AudioSource::getEmptyProperties();
        ap.name = "take 2"; ap.persistentID = "take2"; ap.sampleCount = t2.audio.getNumSamples(); ap.sampleRate = SR; ap.channelCount = 1;
        {
            const ARAEditGuard edit (dc);
            t2.source = std::make_unique<ARAHostModel::AudioSource> (MemorySource::Converter::toHostRef (&t2), dc, ap);
            t2.source->enableAudioSourceSamplesAccess (true);
        }
        Thread::sleep (5);
        {
            const ARAEditGuard edit (dc);
            t2.source->enableAudioSourceSamplesAccess (false);
            t2.source.reset();
        }
        MessageManager::getInstance()->runDispatchLoopUntil (100);
        dc.notifyModelUpdates();
        check (true, "a take removed while it's being read: no crash");
    }

    plugin->releaseResources();
    renderer.remove (*region);
    {
        const ARAEditGuard edit (dc);
        take.source->enableAudioSourceSamplesAccess (false);
        region.reset(); mod.reset(); take.source.reset(); seq.reset(); ctx.reset();
    }
    doc.reset();
    factory = {};
    plugin.reset();
    std::printf ("\n%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
