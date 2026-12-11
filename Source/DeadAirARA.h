#pragma once
// DEAD AIR - ARA MODE (on the clip)
// Applied to the guitar clip itself (Studio Pro: drag Dead Air onto the clip; Logic, Cubase, Reaper: as an
// ARA extension), Dead Air reads the whole take as soon as the DAW lets it and learns the amp's hum and hiss
// from the take's longest quiet stretch. Playback then starts with the noise already known: no second of
// listening, no hum through the first gaps, and no latency (the look-ahead reads the clip ahead instead).
//
//   DeadAirDocumentController  one per song: reads each take on a background thread (the noise profile)
//   DeadAirRenderer            one per Dead Air instance: plays its clips through the gate, primed with the
//                              take's profile and this instance's RELEASE / HEAR REMOVED
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "DeadAirEngine.h"

#if JucePlugin_Enable_ARA
#include <map>
#include <memory>
#include <mutex>
#include <set>

class DeadAirDocumentController;
class DeadAirRenderer;

//==============================================================================
// One read of one take, start to finish, off the DAW's threads
class DeadAirAnalysisJob : public juce::ThreadPoolJob
{
public:
    DeadAirAnalysisJob (DeadAirDocumentController& dcIn, juce::ARAAudioSource* src)
        : juce::ThreadPoolJob ("Dead Air analysis"), dc (dcIn), source (src),
          reader (std::make_unique<juce::ARAAudioSourceReader> (src)),   // made on the document thread, read here
          channels (juce::jmax (1, (int) src->getChannelCount())), length (src->getSampleCount()), rate (src->getSampleRate())
    {}
    JobStatus runJob() override;
    juce::ARAAudioSource* getSource() const { return source; }
private:
    DeadAirDocumentController& dc;
    juce::ARAAudioSource* source;
    std::unique_ptr<juce::ARAAudioSourceReader> reader;
    int channels;
    juce::int64 length;
    double rate;
};

//==============================================================================
class DeadAirDocumentController final : public juce::ARADocumentControllerSpecialisation
{
public:
    using juce::ARADocumentControllerSpecialisation::ARADocumentControllerSpecialisation;
    ~DeadAirDocumentController() override { pool.removeAllJobs (true, 4000); }

    // the noise profile of a take (nullptr until it's read, or if the take never goes quiet). Any thread.
    std::shared_ptr<const bkill::NoiseProfile> profileFor (const juce::ARAAudioSource* src) const
    {
        const std::lock_guard<std::mutex> l (lock);
        const auto it = profiles.find (src);
        return it == profiles.end() ? nullptr : it->second;
    }
    std::atomic<int> profileVersion { 0 };   // goes up whenever a profile arrives or goes
    bool isReading (const juce::ARAAudioSource* src) const { const std::lock_guard<std::mutex> l (lock); return reading.count (src) > 0; }

    // from the job
    void analysisDone (juce::ARAAudioSource* src, bkill::NoiseProfile p)
    {
        {
            const std::lock_guard<std::mutex> l (lock);
            reading.erase (src);
            if (live.count (src) == 0) return;
            if (p.valid()) profiles[src] = std::make_shared<const bkill::NoiseProfile> (std::move (p));
            else profiles.erase (src);
        }
        ++profileVersion;
        // let the DAW know the clip's sound changed (redraws, re-renders)
        juce::MessageManager::callAsync ([this, src, safe = juce::WeakReference<DeadAirDocumentController> (this)]
        {
            if (safe == nullptr) return;
            { const std::lock_guard<std::mutex> l (lock); if (live.count (src) == 0) return; }
            for (auto* mod : src->getAudioModifications())
                for (auto* region : mod->getPlaybackRegions())
                    region->notifyContentChanged (juce::ARAContentUpdateScopes::samplesAreAffected(), true);
        });
    }

    void addRenderer (DeadAirRenderer* r) { renderers.insert (r); }
    void removeRenderer (DeadAirRenderer* r) { renderers.erase (r); }

protected:
    juce::ARAAudioSource* doCreateAudioSource (juce::ARADocument* document, ARA::ARAAudioSourceHostRef hostRef) noexcept override
    {
        auto* src = new juce::ARAAudioSource (document, hostRef);
        src->addListener (&watcher);
        { const std::lock_guard<std::mutex> l (lock); live.insert (src); }
        return src;
    }
    juce::ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override;

    // nothing of our own to store in the song: the profile is read again from the audio, the knobs live in
    // each plugin's own state
    bool doRestoreObjectsFromStream (juce::ARAInputStream& input, const juce::ARARestoreObjectsFilter*) noexcept override { return ! input.failed(); }
    bool doStoreObjectsToStream (juce::ARAOutputStream&, const juce::ARAStoreObjectsFilter*) noexcept override { return true; }

private:
    struct Watcher : juce::ARAAudioSource::Listener
    {
        explicit Watcher (DeadAirDocumentController& d) : dc (d) {}
        void didEnableAudioSourceSamplesAccess (juce::ARAAudioSource* s, bool enable) override { dc.accessChanged (s, enable); }
        void doUpdateAudioSourceContent (juce::ARAAudioSource* s, juce::ARAContentUpdateScopes scopes) override { dc.contentChanged (s, scopes); }
        void didUpdateAudioSourceProperties (juce::ARAAudioSource* s) override { dc.propertiesChanged (s); }
        void willDestroyAudioSource (juce::ARAAudioSource* s) override { dc.sourceGoing (s); }
        DeadAirDocumentController& dc;
    };
    Watcher watcher { *this };

    void accessChanged (juce::ARAAudioSource* src, bool enable)
    {
        if (! enable) { cancel (src); return; }
        reopenReaders (src);   // a read-ahead that started before the DAW allowed reading holds silence
        if (profileFor (src) == nullptr) start (src);
    }
    void contentChanged (juce::ARAAudioSource* src, juce::ARAContentUpdateScopes scopes)
    {
        if (! scopes.affectSamples()) return;
        cancel (src);
        { const std::lock_guard<std::mutex> l (lock); profiles.erase (src); }
        ++profileVersion;
        reopenReaders (src);
        if (src->isSampleAccessEnabled()) start (src);
    }
    void propertiesChanged (juce::ARAAudioSource* src)
    {
        if (auto p = profileFor (src); p != nullptr && std::abs (p->fs - src->getSampleRate()) > 0.5)
            contentChanged (src, juce::ARAContentUpdateScopes::samplesAreAffected());
    }
    void sourceGoing (juce::ARAAudioSource* src)
    {
        cancel (src);
        src->removeListener (&watcher);
        { const std::lock_guard<std::mutex> l (lock); live.erase (src); profiles.erase (src); reading.erase (src); }
        ++profileVersion;
    }
    void start (juce::ARAAudioSource* src)
    {
        cancel (src);
        auto* job = new DeadAirAnalysisJob (*this, src);
        jobs[src] = job;
        { const std::lock_guard<std::mutex> l (lock); reading.insert (src); }
        pool.addJob (job, true);
    }
    void cancel (juce::ARAAudioSource* src)
    {
        if (auto it = jobs.find (src); it != jobs.end())
        {
            pool.removeJob (it->second, true, 4000);
            jobs.erase (it);
        }
        const std::lock_guard<std::mutex> l (lock);
        reading.erase (src);
    }
    void reopenReaders (juce::ARAAudioSource* src);

    std::set<DeadAirRenderer*> renderers;   // document thread only
    juce::ThreadPool pool { juce::ThreadPoolOptions{}.withThreadName ("Dead Air ARA").withNumberOfThreads (1) };
    std::map<juce::ARAAudioSource*, DeadAirAnalysisJob*> jobs;   // document thread only
    mutable std::mutex lock;
    std::map<const juce::ARAAudioSource*, std::shared_ptr<const bkill::NoiseProfile>> profiles;
    std::set<const juce::ARAAudioSource*> live, reading;

    JUCE_DECLARE_WEAK_REFERENCEABLE (DeadAirDocumentController)
};

inline juce::ThreadPoolJob::JobStatus DeadAirAnalysisJob::runJob()
{
    if (source != nullptr) source->notifyAnalysisProgressStarted();
    bkill::Engine eng;
    eng.prepare (rate);
    eng.setCaptureBest (true);
    const int block = 16384;
    juce::AudioBuffer<float> buf (channels, block);
    for (juce::int64 pos = 0; pos < length; pos += block)
    {
        if (shouldExit()) return jobHasFinished;
        const int n = (int) juce::jmin ((juce::int64) block, length - pos);
        // the DAW may be busy or have switched access off: give it a moment, then give up (the next
        // "access on" starts a new read)
        bool ok = false;
        for (int tries = 0; tries < 50 && ! ok && ! shouldExit(); ++tries)
        {
            ok = reader->isValid() && reader->read (&buf, 0, n, pos, true, true);
            if (! ok) juce::Thread::sleep (20);
        }
        if (! ok) return jobHasFinished;
        eng.process (buf.getWritePointer (0), channels > 1 ? buf.getWritePointer (1) : nullptr, n);
        if (source != nullptr && (pos / block) % 32 == 0) source->notifyAnalysisProgressUpdated ((float) ((double) pos / (double) juce::jmax ((juce::int64) 1, length)));
    }
    if (source != nullptr) source->notifyAnalysisProgressCompleted();
    dc.analysisDone (source, eng.takeBestProfile());
    return jobHasFinished;
}

//==============================================================================
// Plays the clips back through the gate
class DeadAirRenderer final : public juce::ARAPlaybackRenderer
{
public:
    DeadAirRenderer (ARA::PlugIn::DocumentController* d, DeadAirDocumentController& dcIn) : juce::ARAPlaybackRenderer (d), dc (dcIn) { dc.addRenderer (this); }
    ~DeadAirRenderer() override { dc.removeRenderer (this); stopJanitor(); dropSpareReaders(); }

    // document thread: this take can be read now (again)
    void reopen (juce::ARAAudioSource* src)
    {
        if (! prepared || std::find (sources.begin(), sources.end(), src) == sources.end()) return;
        delete pending.exchange (makeReaders().release());
    }

    // RELEARN on the clip (UI thread): forget the take's profile and learn from where it plays
    void relearn()
    {
        const std::lock_guard<std::mutex> l (lanesLock);   // the lanes are only rebuilt in prepareToPlay
        for (auto& [region, lane] : lanes) { juce::ignoreUnused (region); lane->eng.requestRelearn(); }
    }

    // the plugin's knobs, every block (audio thread)
    void setKnobs (float release, bool listen) { tightness = release; hearRemoved = listen; }

    void prepareToPlay (double sampleRateIn, int maxBlock, int numChannelsIn, juce::AudioProcessor::ProcessingPrecision,
                        AlwaysNonRealtime alwaysNonRealtime) override
    {
        stopJanitor();
        dropSpareReaders();
        sampleRate = sampleRateIn; maximumSamplesPerBlock = juce::jmax (64, maxBlock); numChannels = numChannelsIn;
        sources.clear();
        const std::lock_guard<std::mutex> l (lanesLock);
        activeLane = nullptr;
        lanes.clear();
        buffered = alwaysNonRealtime == AlwaysNonRealtime::no;
        for (auto* region : getPlaybackRegions())
        {
            auto* src = region->getAudioModification()->getAudioSource();
            if (std::find (sources.begin(), sources.end(), src) == sources.end()) sources.push_back (src);
            auto lane = std::make_unique<Lane>();
            lane->eng.prepare (sampleRate);
            lanes[region] = std::move (lane);
        }
        readers = makeReaders();
        sourceBuffer.setSize (2, maximumSamplesPerBlock);
        mixBuffer.setSize (juce::jmax (1, numChannels), maximumSamplesPerBlock);
        prepared = true;
        startJanitor();
    }

    void releaseResources() override { prepared = false; stopJanitor(); dropSpareReaders(); readers.reset(); }

    bool processBlock (juce::AudioBuffer<float>& buffer, juce::AudioProcessor::Realtime realtime,
                       const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept override
    {
        const int numSamples = buffer.getNumSamples();
        const auto blockStart = positionInfo.getTimeInSamples().orFallback (0);
        if (retired.load() == nullptr)
            if (auto* fresh = pending.exchange (nullptr)) { retired.store (readers.release()); readers.reset (fresh); }
        if (readers == nullptr) { buffer.clear(); return true; }
        bool success = true, any = false;
        const float tight = tightness.load();
        const bool listen = hearRemoved.load();

        if (positionInfo.getIsPlaying())
        {
            const auto blockRange = juce::Range<juce::int64>::withStartAndLength (blockStart, numSamples);
            for (auto* region : getPlaybackRegions())
            {
                const auto playRange = region->getSampleRange (sampleRate, juce::ARAPlaybackRegion::IncludeHeadAndTail::no);
                auto range = blockRange.getIntersectionWith (playRange);
                if (range.isEmpty()) continue;
                const juce::Range<juce::int64> modRange { region->getStartInAudioModificationSamples(), region->getEndInAudioModificationSamples() };
                const auto offset = modRange.getStart() - playRange.getStart();
                range = range.getIntersectionWith (modRange.movedToStartAt (playRange.getStart()));
                if (range.isEmpty()) continue;

                auto* src = region->getAudioModification()->getAudioSource();
                auto it = readers->find (src);
                auto lit = lanes.find (region);
                if (it == readers->end() || lit == lanes.end() || std::abs (src->getSampleRate() - sampleRate) > 0.5) { success = false; continue; }
                if (it->second.buffered) static_cast<juce::BufferingAudioReader*> (it->second.reader.get())->setReadTimeout (realtime == juce::AudioProcessor::Realtime::no ? 100 : 0);
                auto& lane = *lit->second;
                auto& eng = lane.eng;
                eng.setTightness (tight);
                eng.setListenRemoved (listen);

                const int n = (int) range.getLength(), at = (int) (range.getStart() - blockStart);
                const auto srcStart = range.getStart() + offset;
                const int srcCh = juce::jlimit (1, 2, (int) src->getChannelCount());
                const int D = eng.latencySamples();

                // a jump (start, seek, loop) or a new profile: start again, primed, and run the gate over the
                // clip just before this point so it is already in step
                bool fresh = srcStart != lane.next;
                if (const int pv = dc.profileVersion.load(); pv != lane.seenVersion)   // only look when something changed
                {
                    lane.seenVersion = pv;
                    auto profile = dc.profileFor (src);
                    if (profile != lane.profile) { lane.profile = std::move (profile); fresh = true; }
                }
                if (fresh)
                {
                    eng.reset();
                    if (lane.profile != nullptr) eng.primeWith (*lane.profile);
                    const juce::int64 preroll = (juce::int64) (eng.latencySamples() + juce::roundToInt (0.12 * sampleRate) + 4096);
                    for (juce::int64 p = srcStart - preroll; p < srcStart; )
                    {
                        const int m = (int) juce::jmin ((juce::int64) maximumSamplesPerBlock, srcStart - p);
                        if (! it->second.reader->read (&sourceBuffer, 0, m, p + D, true, true)) { success = false; break; }
                        eng.process (sourceBuffer.getWritePointer (0), srcCh > 1 ? sourceBuffer.getWritePointer (1) : nullptr, m);
                        p += m;
                    }
                }
                // the look-ahead reads the clip ahead, so what comes out lines up with the clip (no latency)
                if (! it->second.reader->read (&sourceBuffer, 0, n, srcStart + D, true, true)) { success = false; lane.next = -1; continue; }
                eng.process (sourceBuffer.getWritePointer (0), srcCh > 1 ? sourceBuffer.getWritePointer (1) : nullptr, n);
                lane.next = srcStart + n;
                activeLane = &lane;

                for (int c = 0; c < numChannels; ++c)
                {
                    const float* x = sourceBuffer.getReadPointer (srcCh > 1 ? juce::jmin (c, 1) : 0);
                    if (srcCh > 1 && numChannels == 1)   // stereo clip, mono track
                        for (int i = 0; i < n; ++i) { const float v = 0.5f * (sourceBuffer.getSample (0, i) + sourceBuffer.getSample (1, i)); if (any) buffer.addSample (0, at + i, v); else mixBuffer.setSample (0, i, v); }
                    else
                        for (int i = 0; i < n; ++i) { if (any) buffer.addSample (c, at + i, x[i]); else mixBuffer.setSample (c, i, x[i]); }
                }
                if (! any)
                {
                    buffer.clear();
                    for (int c = 0; c < numChannels; ++c) buffer.copyFrom (c, at, mixBuffer, c, 0, n);
                    any = true;
                }
            }
        }
        if (! any) buffer.clear();
        return success;
    }
    using juce::ARAPlaybackRenderer::processBlock;

    // the gate that played last, for the editor and The Master (audio thread: copy into the plugin's readouts)
    void copyReadouts (bkill::Telemetry& to, bool spectra) const
    {
        auto* lane = activeLane;
        if (lane == nullptr) return;
        const auto& t = lane->eng.tele;
        to.state.store (t.state.load()); to.floorDb.store (t.floorDb.load()); to.inDb.store (t.inDb.load());
        to.outDb.store (t.outDb.load()); to.removedDb.store (t.removedDb.load()); to.levelDb.store (t.levelDb.load());
        to.clampAgo.store (t.clampAgo.load()); to.numBins.store (t.numBins.load()); to.binHz.store (t.binHz.load());
        if (spectra)
            for (int b = 0, nb = juce::jmin (t.numBins.load(), bkill::Telemetry::kMaxBins); b < nb; ++b)
            {
                to.inSpec[b].store (t.inSpec[b].load()); to.noiseSpec[b].store (t.noiseSpec[b].load()); to.outSpec[b].store (t.outSpec[b].load());
            }
    }

    // ---- for the editor: how the takes stand
    struct View { int clips = 0, profiled = 0, reading = 0; float quietSeconds = 0; };
    View view() const
    {
        View v;
        v.clips = (int) sources.size();
        for (auto* src : sources)
        {
            if (auto p = dc.profileFor (src)) { ++v.profiled; v.quietSeconds = juce::jmax (v.quietSeconds, p->quietSeconds); }
            else if (dc.isReading (src)) ++v.reading;
        }
        return v;
    }

private:
    struct Lane
    {
        bkill::Engine eng;
        juce::int64 next = -1;                                 // where the last block ended in the take
        int seenVersion = -1;
        std::shared_ptr<const bkill::NoiseProfile> profile;   // the take's, as last seen
    };

    // frees readers the audio thread swapped out
    struct Janitor : juce::Thread
    {
        explicit Janitor (DeadAirRenderer& r) : juce::Thread ("Dead Air janitor"), owner (r) {}
        void run() override { while (! threadShouldExit()) { delete owner.retired.exchange (nullptr); wait (60); } }
        DeadAirRenderer& owner;
    };
    void startJanitor() { janitor = std::make_unique<Janitor> (*this); janitor->startThread(); }
    void stopJanitor() { if (janitor != nullptr) { janitor->stopThread (2000); janitor.reset(); } }

    struct Reader { std::unique_ptr<juce::AudioFormatReader> reader; bool buffered = false; };
    using ReaderMap = std::map<juce::ARAAudioSource*, Reader>;
    std::unique_ptr<ReaderMap> makeReaders()
    {
        auto m = std::make_unique<ReaderMap>();
        for (auto* src : sources)
        {
            auto r = std::make_unique<juce::ARAAudioSourceReader> (src);
            if (buffered)
                (*m)[src] = { std::make_unique<juce::BufferingAudioReader> (r.release(), *timeSlice, juce::jmax (4 * maximumSamplesPerBlock, juce::roundToInt (2.0 * sampleRate))), true };
            else
                (*m)[src] = { std::move (r), false };
        }
        return m;
    }
    void dropSpareReaders() { delete pending.exchange (nullptr); delete retired.exchange (nullptr); }
    struct SharedThread : juce::TimeSliceThread { SharedThread() : juce::TimeSliceThread ("Dead Air reader") { startThread(); } };

    DeadAirDocumentController& dc;
    juce::SharedResourcePointer<SharedThread> timeSlice;
    std::unique_ptr<ReaderMap> readers;
    std::atomic<ReaderMap*> pending { nullptr }, retired { nullptr };
    std::vector<juce::ARAAudioSource*> sources;
    std::map<const juce::ARAPlaybackRegion*, std::unique_ptr<Lane>> lanes;
    Lane* activeLane = nullptr;
    std::mutex lanesLock;
    bool buffered = true;
    std::atomic<bool> prepared { false };
    juce::AudioBuffer<float> sourceBuffer, mixBuffer;
    double sampleRate = 48000.0;
    int maximumSamplesPerBlock = 512, numChannels = 2;
    std::atomic<float> tightness { 0.35f };
    std::atomic<bool> hearRemoved { false };
    std::unique_ptr<Janitor> janitor;
};

inline void DeadAirDocumentController::reopenReaders (juce::ARAAudioSource* src)
{
    for (auto* r : renderers) r->reopen (src);
}

inline juce::ARAPlaybackRenderer* DeadAirDocumentController::doCreatePlaybackRenderer() noexcept
{
    return new DeadAirRenderer (getDocumentController(), *this);
}
#endif
