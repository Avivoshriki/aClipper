#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

//==============================================================================
struct Clipper : AudioProcessor
{
    AudioProcessorValueTreeState state { *this, nullptr, "state", layout() };
    std::atomic<float> inPeak[2] {}, outPeak[2] {}, grDb { 0 };

    // input peaks for the scrolling waveform (audio thread -> UI)
    static constexpr int fifoSize = 2048;
    AbstractFifo fifo { fifoSize };
    float fifoData[fifoSize] {};

    Clipper() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                                 .withOutput ("Out", AudioChannelSet::stereo())) {}

    static AudioProcessorValueTreeState::ParameterLayout layout()
    {
        auto f = [] (const char* id, const char* name, float lo, float hi, float def)
        {
            return std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name,
                        NormalisableRange<float> (lo, hi, 0.1f), def,
                        AudioParameterFloatAttributes().withLabel ("dB"));
        };
        return { f ("in", "Input", -24, 24, 0), f ("ceil", "Ceiling", -24, 0, 0),
                 f ("knee", "Knee", 0, 12, 4), f ("out", "Output", -24, 24, 0),
                 std::make_unique<AudioParameterBool> (ParameterID { "solo", 1 }, "Solo", false),
                 std::make_unique<AudioParameterBool> (ParameterID { "os", 1 }, "Oversample", true) };
    }

    float get (const char* id) const { return state.getRawParameterValue (id)->load(); }

    void prepareToPlay (double sampleRate, int expectedBlock) override
    {
        maxBlock = jmax (1, expectedBlock);
        os.initProcessing ((size_t) maxBlock);
        os.reset();
        osWasOn = get ("os") > 0.5f;
        setLatencySamples (osWasOn ? roundToInt (os.getLatencyInSamples()) : 0);
        samplesPerColumn = jmax (1, roundToInt (sampleRate / 200.0));
        columnCount = 0;
        columnPeak = 0;
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto in = l.getMainInputChannelSet();
        return in == l.getMainOutputChannelSet()
            && (in == AudioChannelSet::mono() || in == AudioChannelSet::stereo());
    }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        // some hosts send blocks larger than announced
        for (int start = 0; start < buffer.getNumSamples(); start += maxBlock)
        {
            AudioBuffer<float> part (buffer.getArrayOfWritePointers(), buffer.getNumChannels(),
                                     start, jmin (maxBlock, buffer.getNumSamples() - start));
            processPart (part);
        }
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "aClipper"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& dest) override
    {
        if (auto xml = state.copyState().createXml())
            copyXmlToBinary (*xml, dest);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            if (xml->hasTagName (state.state.getType()))
                state.replaceState (ValueTree::fromXml (*xml));
    }

private:
    dsp::Oversampling<float> os { 2, 2, dsp::Oversampling<float>::filterHalfBandFIREquiripple, true, true };
    bool osWasOn = true;
    int maxBlock = 512, samplesPerColumn = 240, columnCount = 0;
    float columnPeak = 0;

    static void raise (std::atomic<float>& a, float v) { a.store (jmax (a.load(), v)); }

    void pushColumns (const AudioBuffer<float>& b)
    {
        for (int i = 0; i < b.getNumSamples(); ++i)
        {
            for (int c = 0; c < b.getNumChannels(); ++c)
                columnPeak = jmax (columnPeak, std::abs (b.getSample (c, i)));

            if (++columnCount >= samplesPerColumn)
            {
                const auto scope = fifo.write (1);
                if (scope.blockSize1 > 0) fifoData[scope.startIndex1] = columnPeak;
                columnCount = 0;
                columnPeak = 0;
            }
        }
    }

    void processPart (AudioBuffer<float>& buf)
    {
        const int n = buf.getNumSamples(), channels = jmin (2, buf.getNumChannels());
        const float ceilDb = get ("ceil"), knee = get ("knee");
        const float ceilGain = Decibels::decibelsToGain (ceilDb);
        const float kneeStart = Decibels::decibelsToGain (ceilDb - knee * 0.5f);
        const bool solo = get ("solo") > 0.5f, useOs = get ("os") > 0.5f;

        if (useOs != osWasOn)
        {
            osWasOn = useOs;
            os.reset();
            setLatencySamples (useOs ? roundToInt (os.getLatencyInSamples()) : 0);
        }

        buf.applyGain (Decibels::decibelsToGain (get ("in")));
        for (int c = 0; c < 2; ++c)
            raise (inPeak[c], buf.getMagnitude (jmin (c, channels - 1), 0, n));
        pushColumns (buf);

        float maxGr = 0;
        auto clip = [&] (dsp::AudioBlock<float> block)
        {
            for (size_t c = 0; c < block.getNumChannels(); ++c)
            {
                auto* d = block.getChannelPointer (c);
                for (size_t i = 0; i < block.getNumSamples(); ++i)
                {
                    const float x = d[i], a = std::abs (x);
                    float y = x;
                    if (a > kneeStart)
                    {
                        const float db = Decibels::gainToDecibels (a);
                        float outDb = ceilDb;
                        if (db < ceilDb + knee * 0.5f)   // soft knee region
                        {
                            const float t = db - ceilDb + knee * 0.5f;
                            outDb = db - t * t / (2.0f * jmax (knee, 0.001f));
                        }
                        y = std::copysign (jmin (Decibels::decibelsToGain (outDb), ceilGain), x);
                        maxGr = jmax (maxGr, db - outDb);
                    }
                    d[i] = solo ? x - y : y;
                }
            }
        };

        dsp::AudioBlock<float> block (buf);
        if (useOs)
        {
            clip (os.processSamplesUp (block));
            os.processSamplesDown (block);
            // the downsampling filter can overshoot, so hold the ceiling
            if (! solo)
                for (int c = 0; c < buf.getNumChannels(); ++c)
                    FloatVectorOperations::clip (buf.getWritePointer (c), buf.getReadPointer (c),
                                                 -ceilGain, ceilGain, n);
        }
        else
        {
            clip (block);
        }

        buf.applyGain (Decibels::decibelsToGain (get ("out")));
        for (int c = 0; c < 2; ++c)
            raise (outPeak[c], buf.getMagnitude (jmin (c, channels - 1), 0, n));
        raise (grDb, maxGr);
    }
};

//==============================================================================
static Font font (float size, bool bold = false)
{
    return Font (FontOptions (size, bold ? Font::bold : Font::plain));
}

namespace col
{
    const Colour ink (0xff17181b), orange (0xffff6a3d);
}

enum SkinId { brushed = 0, dark = 1 };

struct Skin
{
    Colour text, subText, screen, screenEdge, under, track, knobFace, knobEdge, box, boxText, meterBack, meter, on, onText, off, knobText;

    static Skin get (int id)
    {
        if (id == dark)   // negative of the white skin, same accent colours
        {
            const Colour light (0xffe6e7e9), deep (0xff0d0e10);
            return { Colours::white, Colour (0xffb6b9bf), deep, Colour (0xff55585e), Colour (0xff4a4e55),
                     Colour (0xff55585e), light, light, light, Colour (0xffc2441f), deep, Colour (0xff2b9e8f),
                     light, col::ink, light, col::ink };
        }
        return { col::ink, Colour (0xff4d5055), col::ink, col::ink, Colour (0xff4a4e55),
                 Colour (0xffb9bbbf), col::ink, col::ink, col::ink, col::orange, col::ink, Colour (0xff2b9e8f),
                 col::ink, Colours::white, col::ink, Colours::white };
    }
};

// drawn once at 2x, so it stays sharp when the window is enlarged
static Image makeBackground (int skin)
{
    Image img (Image::ARGB, 1640, 880, true);
    Graphics g (img);
    g.addTransform (AffineTransform::scale (2.0f));
    const Rectangle<float> all (0, 0, 820, 440);

    {
        const bool isDark = skin == dark;
        g.fillAll (Colour (isDark ? 0xff282a2e : 0xffd9dadc));
        Random r (7);
        for (float y = 0; y < 440; y += 0.5f)
            for (float x = -r.nextFloat() * 200; x < 820;)
            {
                const float length = 40 + r.nextFloat() * 220;
                g.setColour ((r.nextBool() ? Colours::white : Colours::black).withAlpha (r.nextFloat() * (isDark ? 0.055f : 0.07f)));
                g.fillRect (x, y, length, 0.5f);
                x += length;
            }
        g.setColour (Colours::white.withAlpha (isDark ? 0.18f : 0.7f));
        g.fillRect (0, 0, 820, 2);
        g.setGradientFill (ColourGradient (Colours::transparentBlack, 0, 428, Colours::black.withAlpha (0.2f), 0, 440, false));
        g.fillRect (0, 428, 820, 12);
    }
    return img;
}

struct Look : LookAndFeel_V4
{
    Skin skin = Skin::get (brushed);

    int getSliderThumbRadius (Slider&) override { return 9; }

    // input / output: only a small triangle beside the meter
    void drawLinearSlider (Graphics& g, int x, int, int w, int, float pos, float, float,
                           Slider::SliderStyle, Slider& s) override
    {
        const float zeroY = (float) s.getPositionOfValue (0.0);
        g.setColour (skin.subText.withAlpha (0.5f));
        g.fillRect ((float) x + 10, zeroY, (float) w - 30, 1.0f);
        Path tri;
        const float tip = (float) x + (float) w - 20;
        tri.addTriangle (tip, pos, tip + 16, pos - 9, tip + 16, pos + 9);
        g.setColour (col::orange);
        g.fillPath (tri);
    }

    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos,
                           float startAngle, float endAngle, Slider& s) override
    {
        const auto c = Rectangle<int> (x, y, w, h).toFloat().getCentre();
        const float angle = startAngle + pos * (endAngle - startAngle);
        auto arc = [&] (float to, Colour colour)
        {
            Path p;
            p.addCentredArc (c.x, c.y, 47, 47, 0, startAngle, to, true);
            g.setColour (colour);
            g.strokePath (p, PathStrokeType (6.0f));
        };
        arc (endAngle, skin.track);
        arc (angle, col::orange);

        g.setColour (skin.knobFace);
        g.fillEllipse (c.x - 38, c.y - 38, 76, 76);
        g.setColour (skin.knobEdge);
        g.drawEllipse (c.x - 38, c.y - 38, 76, 76, 1.0f);

        g.setColour (skin.knobText);
        g.drawLine ({ c.getPointOnCircumference (30.0f, angle), c.getPointOnCircumference (36.0f, angle) }, 3.0f);
        g.setFont (font (14));
        g.drawText (String (s.getValue(), 1) + " dB", Rectangle<float> (60, 20).withCentre (c),
                    Justification::centred, false);
    }

    void drawButtonBackground (Graphics& g, Button& b, const Colour&, bool over, bool) override
    {
        auto r = b.getLocalBounds().toFloat().reduced (1);
        const float corner = r.getHeight() * 0.5f;
        if (b.getToggleState() || over)
        {
            g.setColour (b.getToggleState() ? skin.on : skin.off.withAlpha (0.1f));
            g.fillRoundedRectangle (r, corner);
        }
        g.setColour (b.getToggleState() ? skin.on : skin.off.withAlpha (0.8f));
        g.drawRoundedRectangle (r, corner, 1.3f);
    }

    void drawButtonText (Graphics& g, TextButton& b, bool, bool) override
    {
        g.setColour (b.getToggleState() ? skin.onText : skin.off);
        g.setFont (font (11.5f, true));
        g.drawText (b.getButtonText(), b.getLocalBounds(), Justification::centred, false);
    }
};

//==============================================================================
struct Screen : Component
{
    static constexpr int columns = 296;
    Clipper& p;
    const Look& look;
    float history[columns] {};
    float gr = 0;
    std::unique_ptr<ParameterAttachment> ceiling;
    bool dragging = false;

    Screen (Clipper& c, const Look& l) : p (c), look (l)
    {
        ceiling = std::make_unique<ParameterAttachment> (*p.state.getParameter ("ceil"),
                                                         [this] (float) { repaint(); });
        setMouseCursor (MouseCursor::UpDownResizeCursor);
    }

    // full height of the screen represents +3 dBFS
    static constexpr float top = 1.4125f;
    float half() const { return (float) getHeight() * 0.5f; }
    float toY (float gain) const { return half() - jmin (gain / top, 1.0f) * half(); }

    void update()
    {
        const int ready = p.fifo.getNumReady();
        if (ready > 0)
        {
            const auto scope = p.fifo.read (ready);
            auto add = [this] (float v)
            {
                std::memmove (history, history + 1, sizeof (float) * (columns - 1));
                history[columns - 1] = v;
            };
            for (int i = 0; i < scope.blockSize1; ++i) add (p.fifoData[scope.startIndex1 + i]);
            for (int i = 0; i < scope.blockSize2; ++i) add (p.fifoData[scope.startIndex2 + i]);
        }
        repaint();
    }

    void paint (Graphics& g) override
    {
        const float w = (float) getWidth(), h = (float) getHeight();
        const auto area = getLocalBounds().toFloat();
        g.setColour (look.skin.screen);
        g.fillRoundedRectangle (area, 10);

        const float ceilDb = p.get ("ceil");
        const float limit = Decibels::decibelsToGain (ceilDb);
        const float step = w / (float) (columns - 1);

        auto shape = [&] (float maxGain)
        {
            Path path;
            path.startNewSubPath (0, half());
            for (int i = 0; i < columns; ++i)
                path.lineTo ((float) i * step, toY (jmin (history[i], maxGain)));
            for (int i = columns; --i >= 0;)
                path.lineTo ((float) i * step, h - toY (jmin (history[i], maxGain)));
            path.closeSubPath();
            return path;
        };
        g.setColour (col::orange);
        g.fillPath (shape (top));
        g.setColour (look.skin.under);
        g.fillPath (shape (limit));

        g.setColour (Colours::white);
        g.fillRect (0.0f, toY (limit) - 0.75f, w, 1.5f);
        g.fillRect (0.0f, h - toY (limit) - 0.75f, w, 1.5f);

        g.setFont (font (13));
        g.drawText ("CEILING " + String (ceilDb, 1) + " dB", 14, 8, 180, 18, Justification::left);
        g.setColour (col::orange);
        g.drawText ("GR " + String (gr, 1) + " dB", (int) w - 134, 8, 120, 18, Justification::right);

        g.setColour (look.skin.screenEdge);
        g.drawRoundedRectangle (area.reduced (0.5f), 10, 1);
    }

    float dbAt (const MouseEvent& e) const
    {
        const float gain = std::abs (half() - e.position.y) / half() * top;
        return jlimit (-24.0f, 0.0f, Decibels::gainToDecibels (gain));
    }
    void mouseDown (const MouseEvent& e) override { dragging = true; ceiling->beginGesture(); mouseDrag (e); }
    void mouseDrag (const MouseEvent& e) override { if (dragging) ceiling->setValueAsPartOfGesture (dbAt (e)); }
    void mouseUp (const MouseEvent&) override     { if (dragging) ceiling->endGesture(); dragging = false; }
};

//==============================================================================
// Everything is laid out on a fixed 820x440 canvas; the editor scales it.
struct Panel : Component
{
    Clipper& p;
    Look& look;
    Screen screen;
    Slider gain[2], knob[2];
    TextButton solo { "SOLO" }, os { "OS" }, skinButton;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> gainLink[2], knobLink[2];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> soloLink, osLink;
    float in[2] { -60, -60 }, out[2] { -60, -60 };
    Image background;
    std::unique_ptr<PropertiesFile> settings;
    int skinId = brushed;

    Panel (Clipper& c, Look& l) : p (c), look (l), screen (c, l)
    {
        setLookAndFeel (&look);
        addAndMakeVisible (screen);
        screen.setBounds (114, 54, 592, 236);

        const char* gainIds[] = { "in", "out" };
        const char* knobIds[] = { "ceil", "knee" };
        for (int i = 0; i < 2; ++i)
        {
            gain[i].setSliderStyle (Slider::LinearVertical);
            gain[i].setTextBoxStyle (Slider::NoTextBox, false, 0, 0);
            gain[i].setSliderSnapsToMousePosition (false);
            addAndMakeVisible (gain[i]);
            gainLink[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.state, gainIds[i], gain[i]);
            gain[i].setBounds (i == 0 ? 26 : 730, 71, 64, 228);

            knob[i].setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
            knob[i].setTextBoxStyle (Slider::NoTextBox, false, 0, 0);
            knob[i].setRotaryParameters (MathConstants<float>::pi * 1.25f,
                                         MathConstants<float>::pi * 2.75f, true);
            addAndMakeVisible (knob[i]);
            knobLink[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.state, knobIds[i], knob[i]);
            knob[i].setBounds (259 + i * 196, 300, 106, 106);
        }
        for (auto* b : { &solo, &os })
        {
            b->setClickingTogglesState (true);
            addAndMakeVisible (*b);
        }
        solo.setBounds (579, 338, 66, 30);
        os.setBounds (655, 338, 66, 30);
        soloLink = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.state, "solo", solo);
        osLink = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.state, "os", os);

        addAndMakeVisible (skinButton);
        skinButton.setBounds (606, 18, 100, 26);
        skinButton.onClick = [this] { setSkin (skinId == brushed ? dark : brushed, true); };

        PropertiesFile::Options options;
        options.applicationName = "aClipper";
        options.folderName = "aPlugins";
        options.filenameSuffix = ".settings";
        options.osxLibrarySubFolder = "Application Support";
        settings = std::make_unique<PropertiesFile> (options);

        // a project keeps its own skin; new instances use the last one chosen
        setSkin ((int) p.state.state.getProperty ("skin", settings->getIntValue ("skin", brushed)), false);
        setSize (820, 440);
    }
    ~Panel() override { setLookAndFeel (nullptr); }

    void setSkin (int id, bool chosenByUser)
    {
        skinId = id == dark ? dark : brushed;
        look.skin = Skin::get (skinId);
        background = makeBackground (skinId);
        skinButton.setButtonText (skinId == dark ? "SKIN: DARK" : "SKIN: WHITE");
        if (chosenByUser)
        {
            p.state.state.setProperty ("skin", skinId, nullptr);
            settings->setValue ("skin", skinId);
            settings->saveIfNeeded();
        }
        repaint();
    }

    void update()
    {
        for (int c = 0; c < 2; ++c)
        {
            in[c] = jmax (in[c] - 1.2f, Decibels::gainToDecibels (p.inPeak[c].exchange (0), -60.0f));
            out[c] = jmax (out[c] - 1.2f, Decibels::gainToDecibels (p.outPeak[c].exchange (0), -60.0f));
        }
        screen.gr = jmax (screen.gr - 0.3f, p.grDb.exchange (0));
        screen.update();
        repaint (0, 0, 100, 440);
        repaint (720, 0, 100, 440);
    }

    void meter (Graphics& g, int x, const char* title, const float* db, const Slider& s)
    {
        g.setColour (look.skin.subText);
        g.setFont (font (11).withExtraKerningFactor (0.2f));
        g.drawText (title, x - 8, 18, 80, 16, Justification::centred);

        g.setColour (look.skin.box);
        g.fillRoundedRectangle ((float) x, 42, 64, 28, 5);
        g.setColour (look.skin.boxText);
        g.setFont (font (12));
        g.drawText (String (s.getValue(), 1) + " dB", x, 42, 64, 28, Justification::centred);

        for (int c = 0; c < 2; ++c)
        {
            Rectangle<float> bar ((float) x + 14 + (float) c * 14, 80, 11, 210);
            g.setColour (look.skin.meterBack);
            g.fillRoundedRectangle (bar, 3);
            const float level = jlimit (0.0f, 1.0f, (db[c] + 48.0f) / 54.0f);   // -48..+6 dB
            g.setColour (look.skin.meter);
            g.fillRoundedRectangle (bar.removeFromBottom (bar.getHeight() * level), 3);
        }
    }

    void paint (Graphics& g) override
    {
        g.drawImage (background, getLocalBounds().toFloat());

        g.setColour (look.skin.text);
        g.setFont (font (22, true));
        g.drawText ("aClipper", 114, 16, 160, 30, Justification::left);
        g.setColour (look.skin.subText);
        g.setFont (font (13));
        g.drawText ("by aPlugins", 218, 19, 120, 26, Justification::left);

        meter (g, 26, "INPUT", in, gain[0]);
        meter (g, 730, "OUTPUT", out, gain[1]);

        g.setColour (look.skin.subText);
        g.setFont (font (11).withExtraKerningFactor (0.18f));
        g.drawText ("CEILING", 259, 408, 106, 16, Justification::centred);
        g.drawText ("KNEE", 455, 408, 106, 16, Justification::centred);
    }
};

struct Editor : AudioProcessorEditor, private Timer
{
    Clipper& p;
    Look look;
    Panel panel;

    Editor (Clipper& c) : AudioProcessorEditor (c), p (c), panel (c, look)
    {
        addAndMakeVisible (panel);

        setResizable (true, true);
        setResizeLimits (560, 300, 1640, 880);
        getConstrainer()->setFixedAspectRatio (820.0 / 440.0);
        setSize (560, 300);   // always opens at the smallest size
        startTimerHz (30);
    }

    void resized() override
    {
        const float scale = (float) getWidth() / 820.0f;
        panel.setTransform (AffineTransform::scale (scale));
    }
    void timerCallback() override { panel.update(); }
};

AudioProcessorEditor* Clipper::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Clipper(); }
