#include "PluginProcessor.h"
#include "DeadAirARA.h"
#include "Rebel.h"
#include "PluginEditor.h"

#ifndef JucePlugin_VersionString
 #define JucePlugin_VersionString "dev"
#endif

using APVTS = juce::AudioProcessorValueTreeState;

APVTS::ParameterLayout DeadAirProcessor::createLayout()
{
    using namespace juce;
    std::vector<std::unique_ptr<RangedAudioParameter>> ps;

    // The only "taste" control: how a note is let go once it sinks into the noise.
    ps.push_back (std::make_unique<AudioParameterFloat> (
        ParameterID { "release", 1 }, "Release", NormalisableRange<float> (0.0f, 1.0f), 0.35f,
        AudioParameterFloatAttributes()
            .withStringFromValueFunction ([] (float v, int)
            {
                if (v < 0.15f) return String ("Natural");
                if (v > 0.85f) return String ("Tight");
                return String (roundToInt (v * 100.0f)) + "% tight";
            })
            .withValueFromStringFunction ([] (const String& t)
            {
                if (t.containsIgnoreCase ("nat")) return 0.0f;
                if (t.equalsIgnoreCase ("tight")) return 1.0f;
                return t.retainCharacters ("0123456789.").getFloatValue() / 100.0f;
            })));

    ps.push_back (std::make_unique<AudioParameterBool> (ParameterID { "listen", 1 }, "Hear Removed", false));
    ps.push_back (cdrebel::makeParam());
    return { ps.begin(), ps.end() };
}

DeadAirProcessor::DeadAirProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "DEADAIR", createLayout())
{
    releaseParam = apvts.getRawParameterValue ("release");
    listenParam = apvts.getRawParameterValue ("listen");

    link = std::make_unique<Link> ("buzzkill", "Dead Air", JucePlugin_VersionString, apvts, juce::StringArray { "release", "listen" });
    link->onOtherMessage = [this] (const juce::var& m)
    {
        if (m.getProperty ("type", "").toString() == "measure-reset") statsReset = true;   // The Master's RESET: start counting again
    };
    link->extraStatus = [this]
    {
        auto* o = new juce::DynamicObject();
        const auto& t = engine.tele;
        const auto n = playSamples.load();
        o->setProperty ("track", getTrackName());
        o->setProperty ("learned", t.state.load() != 0 && t.floorDb.load() > -119.0f);
        o->setProperty ("floorDb", (double) t.floorDb.load());
        o->setProperty ("playDb", n > 0 ? 10.0 * std::log10 (std::max (1e-20, playPow.load() / (double) n)) : -120.0);
        o->setProperty ("seconds", (double) n / std::max (1.0, currentRate));
        o->setProperty ("state", t.state.load());
        return juce::var (o);
    };
}

bool DeadAirProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo()) return false;
    return layouts.getMainInputChannelSet() == out;
}

void DeadAirProcessor::releaseResources()
{
   #if JucePlugin_Enable_ARA
    releaseResourcesForARA();
   #endif
}

void DeadAirProcessor::relearn()
{
   #if JucePlugin_Enable_ARA
    if (isBoundToARA())
        if (auto* r = getPlaybackRenderer<DeadAirRenderer>()) { r->relearn(); return; }
   #endif
    engine.requestRelearn();
}

DeadAirProcessor::AraView DeadAirProcessor::araView() const
{
    if (testView != nullptr) return *testView;
    AraView v;
   #if JucePlugin_Enable_ARA
    if (! isBoundToARA()) return v;
    v.bound = true;
    if (auto* r = getPlaybackRenderer<DeadAirRenderer>())
    {
        const auto rv = r->view();
        v.clips = rv.clips; v.profiled = rv.profiled; v.reading = rv.reading; v.quietSeconds = rv.quietSeconds;
    }
   #endif
    return v;
}

void DeadAirProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentRate = sampleRate;
   #if JucePlugin_Enable_ARA
    prepareToPlayForARA (sampleRate, samplesPerBlock, getMainBusNumOutputChannels(), getProcessingPrecision());
    if (isBoundToARA()) { engine.prepare (sampleRate); setLatencySamples (0); return; }   // on the clip: it reads ahead instead
   #else
    juce::ignoreUnused (samplesPerBlock);
   #endif
    engine.prepare (sampleRate);          // 5 ms look-ahead: fine to play through live
    setLatencySamples (engine.latencySamples());
}

void DeadAirProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int nIn = getTotalNumInputChannels(), nOut = getTotalNumOutputChannels();
    for (int c = nIn; c < nOut; ++c) buffer.clear (c, 0, n);
    if (n == 0 || nIn == 0) return;

   #if JucePlugin_Enable_ARA
    // on the clip: the clip comes from the take itself, through the gate, primed with the take's noise
    if (isBoundToARA())
    {
        auto mb = getBusBuffer (buffer, false, 0);
        auto* r = getPlaybackRenderer<DeadAirRenderer>();
        if (r != nullptr) r->setKnobs (releaseParam->load(), listenParam->load() > 0.5f);
        processBlockForARA (mb, isRealtime(), getPlayHead());
        if (r != nullptr) r->copyReadouts (engine.tele, (++readoutCount % 4) == 0);
        double outPow = 0;
        for (int c = 0; c < mb.getNumChannels(); ++c) for (int i = 0; i < n; ++i) outPow += (double) mb.getSample (c, i) * mb.getSample (c, i);
        outPow /= juce::jmax (1, mb.getNumChannels() * n);
        link->env.addPowers (outPow, outPow, n);
        if (statsReset.exchange (false)) { playPow = 0; playSamples = 0; }
        if (engine.tele.state.load() == 1) { playPow = playPow.load() + outPow * n; playSamples += n; }
        return;
    }
   #endif

    auto& eng = engine;
    eng.setTightness (releaseParam->load());
    eng.setListenRemoved (listenParam->load() > 0.5f);

    float* L = buffer.getWritePointer (0);
    float* R = nIn > 1 && nOut > 1 ? buffer.getWritePointer (1) : nullptr;
    auto power = [&]
    {
        double s = 0;
        for (int i = 0; i < n; ++i) s += R != nullptr ? 0.5 * ((double) L[i] * L[i] + (double) R[i] * R[i]) : (double) L[i] * L[i];
        return s / n;
    };
    const double inPow = power();
    eng.process (L, R, n);
    if (nIn == 1 && nOut > 1) buffer.copyFrom (1, 0, buffer, 0, 0, n);
    link->env.addPowers (inPow, power(), n);
    if (statsReset.exchange (false)) { playPow = 0; playSamples = 0; }
    if (eng.tele.state.load() == 1) { playPow = playPow.load() + inPow * n; playSamples += n; }
}

void DeadAirProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml()) copyXmlToBinary (*xml, destData);
}

void DeadAirProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
}

juce::AudioProcessorEditor* DeadAirProcessor::createEditor() { return new DeadAirEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new DeadAirProcessor(); }

#if JucePlugin_Enable_ARA
const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<DeadAirDocumentController>();
}
#endif
