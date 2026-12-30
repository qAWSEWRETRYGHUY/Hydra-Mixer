#include "UiWatch.h"
#include "Settings.h"
#include "state/VoicemeeterImport.h"
#include "state/Session.h"
#include "state/Autostart.h"
#include "state/Install.h"
#include "state/Updater.h"
#include "state/VacCables.h"
#include "engine/NetLink.h"
#include "engine/PhoneCamera.h"
#include <thread>
#include "remote/RemoteControl.h"
#include "remote/QrCode.h"

namespace hydra
{
/** Puts an "i" right after a title label's text. */
static void placeInfoAfter (InfoButton& info, const juce::Label& title)
{
    const int w = juce::GlyphArrangement::getStringWidthInt (title.getFont(), title.getText());
    info.setBounds (title.getX() + w + 10, title.getY() + (title.getHeight() - InfoButton::kSize) / 2, InfoButton::kSize, InfoButton::kSize);
}

namespace
{
void styleLabel (juce::Label& l, bool dim = true, float size = 13.0f)
{
    l.setFont (theme::font (size));
    l.setColour (juce::Label::textColourId, dim ? theme::textDim : theme::text);
}

/** Base of every settings page, so they all look alike: sections with a small title in capitals (optionally
    with an "i" that explains it), a fine line between the sections, rows with a label column. */
class SettingsPage : public juce::Component
{
public:
    struct Heading { juce::Label title; InfoButton info; };
    static constexpr int kLabelWidth = 150, kLine = 30, kMaxWidth = 660;

    void paint (juce::Graphics& g) override
    {
        g.setColour (theme::outline.withAlpha (0.6f));
        for (auto& d : dividers) g.fillRect (d);
    }

protected:
    void addHeading (Heading& h, const juce::String& text, const juce::String& info = {}, bool visible = true)
    {
        addChildComponent (h.title);
        h.title.setText (text.toUpperCase(), juce::dontSendNotification);
        h.title.setFont (theme::font (12.0f, true));
        h.title.setColour (juce::Label::textColourId, theme::textDim);
        h.title.setBorderSize ({});
        h.title.setVisible (visible);
        if (info.isNotEmpty())
        {
            h.info.setText (text + "\n" + info);
            addChildComponent (h.info);
            h.info.setVisible (visible);
        }
    }
    static void showHeading (Heading& h, bool shown)
    {
        h.title.setVisible (shown);
        if (h.info.getParentComponent() != nullptr) h.info.setVisible (shown);
    }

    /** Start of resized(): the area of the page. */
    juce::Rectangle<int> beginLayout()
    {
        dividers.clear();
        firstSection = true;
        return getLocalBounds().reduced (24, 18);
    }
    /** A new section at the top of r (with a line above it, except the first one). Returns the title's row
        (room right of the title is free for buttons). */
    juce::Rectangle<int> section (juce::Rectangle<int>& r, Heading& h)
    {
        if (! firstSection)
        {
            r.removeFromTop (14);
            dividers.push_back (r.removeFromTop (1));
            r.removeFromTop (14);
        }
        firstSection = false;
        auto row = r.removeFromTop (22);
        h.title.setBounds (row);
        if (h.info.getParentComponent() != nullptr) placeInfoAfter (h.info, h.title);
        r.removeFromTop (8);
        return row;
    }
    /** Label in the label column, the control right of it (at most w wide). */
    static void labelled (juce::Rectangle<int>& r, juce::Label& l, juce::Component& c, int w = 380)
    {
        auto line = r.removeFromTop (kLine);
        l.setBounds (line.removeFromLeft (kLabelWidth));
        c.setBounds (line.withWidth (juce::jmin (w, line.getWidth())));
        r.removeFromTop (8);
    }
    /** A check box line. */
    static void option (juce::Rectangle<int>& r, juce::Component& b)
    {
        b.setBounds (r.removeFromTop (28).withWidth (juce::jmin (kMaxWidth, r.getWidth())));
    }

private:
    std::vector<juce::Rectangle<int>> dividers;
    bool firstSection = true;
};

/** Check box bound to one of the app preferences (stored with the session). */
void bindPref (UiContext& ctx, juce::ToggleButton& b, bool Session::AppPrefs::* field, const juce::String& text, const juce::String& tip = {})
{
    b.setButtonText (text);
    if (tip.isNotEmpty()) b.setTooltip (tip);
    b.setToggleState (ctx.session != nullptr && ctx.session->prefs.*field, juce::dontSendNotification);
    b.onClick = [&ctx, &b, field]
    {
        if (ctx.session == nullptr) return;
        ctx.session->prefs.*field = b.getToggleState();
        ctx.session->prefsVersion.fetch_add (1);
        if (ctx.prefsChanged) ctx.prefsChanged();
    };
}

juce::StringArray activeHwLabels (const Engine& e)
{
    juce::StringArray l;
    for (int a = 0; a < kMaxHwBuses; ++a) if (e.isBusActive (hwBusIndex (a))) l.add (busLabel (hwBusIndex (a)));
    return l;
}

std::vector<int> activeHwValues (const Engine& e)
{
    std::vector<int> v;
    for (int a = 0; a < kMaxHwBuses; ++a) if (e.isBusActive (hwBusIndex (a))) v.push_back (a);
    return v;
}

//==============================================================================
/** Master device + status, how other devices are handled, monitoring of the selected bus. */
class AudioTab final : public SettingsPage, private juce::Timer
{
public:
    AudioTab (UiContext& c, std::function<void()> changed)
        : ctx (c), onChanged (std::move (changed)),
          monOn (c, *c.engine.monOn, "選択中のバスをモニターする", theme::learn),
          monBus (c, *c.engine.monBus, theme::accentHw, activeHwLabels (c.engine), activeHwValues (c.engine))
    {
        for (auto* l : { &typeL, &devL, &rateL, &bufL }) { addAndMakeVisible (l); styleLabel (*l); }
        for (auto* b : { &typeBox, &devBox, &rateBox, &bufBox }) addAndMakeVisible (b);
        addAndMakeVisible (apply);
        addAndMakeVisible (panel);
        addAndMakeVisible (status);
        styleLabel (status, false);
        status.setJustificationType (juce::Justification::topLeft);
        addHeading (masterH, "マスターデバイス",
                    "マスターデバイスはミキサー全体のクロックです。そのすべての入出力は、"
                    "追加のバッファリングなしで処理されます。可能な限り低いレイテンシーのため、ここではASIOドライバーを使用してください。"
                    "その他のデバイスは、適応型で自己調整するドリフト補正により自動的に同期されます"
                    "。");
        addHeading (statusH, "ステータス");
        addHeading (devicesH, "その他のデバイス", "取り外されていたデバイスや起動時になかったデバイスは、戻ってきたらすぐに再度開かれます"
                                               "（3秒ごとに確認）。オフの場合: 再度選択するか、「ツール > オーディオエンジンを再起動」を使用してください。\n\n"
                                               "Windowsデバイスは既定で1つのモード、低レイテンシー（共有）で提供され、"
                                               "ほぼすべての用途に適しています。エキスパートオプションでは、排他と共有が追加されます。");
        addHeading (monH, "モニタリング（SEL）", "バスのSELを押すと、入力フェーダーでそのバスだけに対する各入力のレベルを設定できます。\n\n"
                                              "モニタリングをオンにすると、選択したバスがモニター出力で聞こえます。通常のミックスはモニタリング中ミュートされるため、"
                                              "モニター対象のバスだけが聞こえます（モニターバスのEQ、フェーダー、リミッターを通ります）。"
                                              "通常に戻るには、もう一度SELを押してください。");
        bindPref (ctx, reconnect, &Session::AppPrefs::autoReconnect,  "デバイスが戻ったら自動的に再接続する");
        bindPref (ctx, expertModes, &Session::AppPrefs::expertDeviceModes, "デバイス選択にすべてのWindowsオーディオモードを表示する（エキスパート）",
                  "オフ: Windowsデバイスは1つのモード、低レイテンシー（共有）でのみ提供され、ほぼすべての用途に適しています。"
                  "オン: 排他（最低レイテンシー、他のアプリからデバイスを使用できなくなります）と共有（互換性用）も表示されます。");
        bindPref (ctx, glitchRestart, &Session::AppPrefs::autoRestartOnGlitch, "音のノイズが続く場合にオーディオエンジンを自動的に再起動する",
                  "Hydraはグリッチを監視します。時間内に準備できなかったブロック、ASIOドライバーが報告するオーバーロード、"
                  "各デバイスのドロップアウトです。繰り返し発生する場合（10秒中6秒）、「ツール > オーディオエンジンを再起動」と同じように再起動します。"
                  "その際、音が短く途切れます。最大で1分に1回、15分間に3回までです。"
                  "Hydraが検知できないドライバー内部のノイズは捕捉できません。Hydraが検知した内容はhydra.logに記録されます。");
        for (auto* b : std::initializer_list<juce::Component*> { &reconnect, &glitchRestart, &expertModes, &monOn, &monBus, &monBusL }) addAndMakeVisible (b);
        styleLabel (monBusL);

        for (auto* t : ctx.engine.getDeviceTypes())
            typeBox.addItem (t->getTypeName(), typeBox.getNumItems() + 1);

        typeBox.onChange = [this] { fillDevices(); };
        devBox.onChange  = [this] { fillFormats(); };
        apply.onClick    = [this] { applyConfig(); };
        panel.onClick    = [this]
        {
            if (auto* d = ctx.engine.getMasterDevice(); d != nullptr && d->hasControlPanel())
                if (d->showControlPanel()) applyConfig();
        };

        loadCurrent();
        startTimerHz (2);
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, masterH);
        labelled (r, typeL, typeBox, 420);
        labelled (r, devL, devBox, 420);
        labelled (r, rateL, rateBox, 420);
        labelled (r, bufL, bufBox, 420);
        auto buttons = r.removeFromTop (32).withTrimmedLeft (kLabelWidth);
        apply.setBounds (buttons.removeFromLeft (150));
        buttons.removeFromLeft (10);
        panel.setBounds (buttons.removeFromLeft (190));
        section (r, statusH);
        status.setBounds (r.removeFromTop (44).withWidth (juce::jmin (kMaxWidth + 100, r.getWidth())));
        section (r, devicesH);
        option (r, reconnect);
        option (r, glitchRestart);
        option (r, expertModes);
        section (r, monH);
        auto row = r.removeFromTop (28);
        monOn.setBounds (row.removeFromLeft (230));
        row.removeFromLeft (24);
        monBusL.setBounds (row.removeFromLeft (110));
        monBus.setBounds (row.removeFromLeft (juce::jmin (300, row.getWidth())));
    }

private:
    void loadCurrent()
    {
        const auto cfg = ctx.engine.getMasterConfig();
        for (int i = 0; i < typeBox.getNumItems(); ++i)
            if (typeBox.getItemText (i) == cfg.typeName) typeBox.setSelectedItemIndex (i, juce::dontSendNotification);
        fillDevices();
        for (int i = 0; i < devBox.getNumItems(); ++i)
            if (devBox.getItemText (i) == cfg.deviceName) devBox.setSelectedItemIndex (i, juce::dontSendNotification);
        fillFormats();
    }

    void fillDevices()
    {
        devBox.clear (juce::dontSendNotification);
        if (auto* t = ctx.engine.findType (typeBox.getText()))
        {
            // No scan here (it froze the window): the lists are read at start and JUCE updates them on device changes.
            for (auto& n : t->getDeviceNames (false))
                devBox.addItem (n, devBox.getNumItems() + 1);
            const int def = t->getDefaultDeviceIndex (false);
            devBox.setSelectedItemIndex (juce::jmax (0, def), juce::dontSendNotification);
        }
        fillFormats();
        panel.setVisible (typeBox.getText() == "ASIO");
    }

    void fillFormats()
    {
        const auto cfg = ctx.engine.getMasterConfig();
        auto* dev = ctx.engine.getMasterDevice();
        const bool same = dev != nullptr && cfg.typeName == typeBox.getText() && cfg.deviceName == devBox.getText();

        juce::Array<double> rates = same ? dev->getAvailableSampleRates() : juce::Array<double> { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };
        juce::Array<int> sizes = same ? dev->getAvailableBufferSizes() : juce::Array<int> { 16, 32, 48, 64, 96, 128, 192, 256, 384, 480, 512, 1024, 2048 };

        rateBox.clear (juce::dontSendNotification);
        for (auto r : rates) rateBox.addItem (juce::String ((int) r) + " Hz", (int) r);
        rateBox.setSelectedId ((int) (same ? dev->getCurrentSampleRate() : 48000.0), juce::dontSendNotification);
        if (rateBox.getSelectedId() == 0) rateBox.setSelectedItemIndex (0, juce::dontSendNotification);

        bufBox.clear (juce::dontSendNotification);
        bufBox.addItem ("デバイスの既定値", 100000);
        const double sr = juce::jmax (1, rateBox.getSelectedId());
        for (auto s : sizes)
            bufBox.addItem (juce::String (s) + " サンプル  (" + juce::String (1000.0 * s / sr, 2) + " ms)", s);
        bufBox.setSelectedId (same ? dev->getCurrentBufferSizeSamples() : 100000, juce::dontSendNotification);
        if (bufBox.getSelectedId() == 0) bufBox.setSelectedId (100000, juce::dontSendNotification);
    }

    void applyConfig()
    {
        MasterConfig cfg;
        cfg.typeName = typeBox.getText();
        cfg.deviceName = devBox.getText();
        cfg.sampleRate = rateBox.getSelectedId() > 0 ? rateBox.getSelectedId() : 48000.0;
        cfg.bufferSize = bufBox.getSelectedId() == 100000 ? 0 : bufBox.getSelectedId();
        const auto err = ctx.engine.setMasterConfig (cfg);
        if (err.isNotEmpty())
            dialog::message (this, dialog::Kind::warning, "オーディオデバイス", err);
        loadCurrent();
        if (onChanged) onChanged();
    }

    Engine::LoadMeter loadMeter;

    void timerCallback() override
    {
        if (! isShowing()) return;
        auto& e = ctx.engine;
        juce::String s;
        if (auto* d = e.getMasterDevice())
            s << "実行中: " << d->getName() << "  |  " << (int) e.getSampleRate() << " Hz  |  "
              << d->getCurrentBufferSizeSamples() << " サンプル\n入出力レイテンシー 約" << juce::String (e.getMasterLatencyMs(), 2)
              << " ms  |  DSP負荷 " << juce::String (loadMeter.update (e) * 100.0f, 1) << " % (ピーク "
              << juce::String (e.getPeakLoad() * 100.0f, 0) << " %)";
        else
            s << "停止しています: " << e.getLastError();
        status.setText (s, juce::dontSendNotification);
    }

    UiContext& ctx;
    std::function<void()> onChanged;
    juce::Label typeL { {}, "ドライバー" }, devL { {}, "デバイス" }, rateL { {}, "サンプルレート" }, bufL { {}, "バッファサイズ" };
    juce::ComboBox typeBox, devBox, rateBox, bufBox;
    juce::TextButton apply { "適用 / 再起動" }, panel { "ASIOコントロールパネル" };
    juce::Label status;
    Heading masterH, statusH, devicesH, monH;
    juce::ToggleButton reconnect, glitchRestart, expertModes;
    juce::Label monBusL { {}, "モニター出力" };
    Switch monOn;
    ChoiceSegments monBus;
};

//==============================================================================
class MidiTab final : public SettingsPage
{
public:
    explicit MidiTab (UiContext& c) : ctx (c)
    {
        addAndMakeVisible (outL); styleLabel (outL);
        addAndMakeVisible (outBox);
        addAndMakeVisible (refresh);
        addHeading (inH, "コントローラー（MIDI入力）",
                    "MIDIラーン: ミキサーの任意のコントロールを右クリックして \"MIDIラーン\" を選ぶか、"
                    "ツールメニュー（レンチ）でMIDIラーンモードを有効にしてコントロールを次々にクリックし、クリックのたびに"
                    "ハードウェアのノブ／フェーダー／ボタンを動かしてください。ボタンはトグル、フェーダー／ノブは絶対値を追従します"
                    "（ピッチベンドフェーダーに対応）。");
        addHeading (feedbackH, "フィードバック", "値をコントローラーへ送り返します。LEDが点灯し、モーターフェーダーが動きます。");
        addHeading (ledH, "LEDフィードバックプロファイル",
                    "ベロシティによるパッドの色です。アクティブ = ボタンがオン、非アクティブ = 割り当て済みだがオフ、未割り当て = 割り当てなし、"
                    "ミュート行 = チャンネルがミュートされた行の未割り当てパッドです。APC mini mk1: 0 オフ、1 緑、3 赤、"
                    "5 黄（2 / 4 / 6 = 点滅）。");
        refresh.onClick = [this] { rebuild(); };
        outBox.onChange = [this]
        {
            ctx.midi.setFeedbackOutput (outBox.getSelectedId() <= 1 ? juce::String() : outBox.getText());
            loadLed(); // an APC mini selects its LED profile automatically
        };

        addAndMakeVisible (faderTop);
        faderTop.setToggleState (ctx.midi.getFaderTopAt0dB(), juce::dontSendNotification);
        faderTop.onClick = [this] { ctx.midi.setFaderTopAt0dB (faderTop.getToggleState()); };
        faderTop.setTooltip ("MIDIに割り当てられたすべてのチャンネル、バス、センドのフェーダーに適用されます（現在割り当て済みのものと、今後ラーンするもの）。"
                             "個別のフェーダーは、右クリック > MIDI Rangeで引き続き調整できます。");

        addAndMakeVisible (ledL); styleLabel (ledL);
        addAndMakeVisible (ledBox);
        const auto presets = LedProfile::presets();
        for (int i = 0; i < (int) presets.size(); ++i) ledBox.addItem (presets[(size_t) i].name, i + 1);
        ledBox.addItem ("カスタム", 100);
        ledBox.onChange = [this]
        {
            const auto presets = LedProfile::presets();
            const int i = ledBox.getSelectedId() - 1;
            if (juce::isPositiveAndBelow (i, (int) presets.size()))
            {
                ctx.midi.setLedProfile (presets[(size_t) i]);
                loadLed();
            }
        };
        static const char* names[] = { "最初のノート", "最後のノート", "行のサイズ", "チャンネル", "アクティブ", "非アクティブ", "未割り当て", "ミュート行" };
        for (int i = 0; i < 8; ++i)
        {
            auto& f = fields[(size_t) i];
            f.caption.setText (names[i], juce::dontSendNotification);
            styleLabel (f.caption, true, 11.5f);
            f.caption.setJustificationType (juce::Justification::centred);
            f.value.setEditable (true, true, false);
            f.value.setJustificationType (juce::Justification::centred);
            f.value.setColour (juce::Label::backgroundColourId, theme::bg);
            f.value.setColour (juce::Label::outlineColourId, theme::outline);
            f.value.onTextChange = [this] { applyFields(); };
            addAndMakeVisible (f.caption);
            addAndMakeVisible (f.value);
        }
        rebuild();
        loadLed();
    }

    void loadLed()
    {
        const auto p = ctx.midi.getLedProfile();
        int id = 100;
        const auto presets = LedProfile::presets();
        for (int i = 0; i < (int) presets.size(); ++i) if (presets[(size_t) i].name == p.name) id = i + 1;
        ledBox.setSelectedId (id, juce::dontSendNotification);
        const int v[8] = { p.firstNote, p.lastNote, p.rowSize, p.channel, p.velOn, p.velOff, p.velUnbound, p.velMuted };
        for (int i = 0; i < 8; ++i)
        {
            fields[(size_t) i].value.setText (juce::String (v[i]), juce::dontSendNotification);
            fields[(size_t) i].value.setEnabled (p.grid);
        }
    }

    void applyFields()
    {
        auto p = ctx.midi.getLedProfile();
        auto val = [this] (int i, int lo, int hi) { return juce::jlimit (lo, hi, fields[(size_t) i].value.getText().getIntValue()); };
        p.firstNote = val (0, 0, 127); p.lastNote = val (1, 0, 127); p.rowSize = val (2, 1, 127); p.channel = val (3, 1, 16);
        p.velOn = val (4, 0, 127); p.velOff = val (5, 0, 127); p.velUnbound = val (6, 0, 127); p.velMuted = val (7, 0, 127);
        p.grid = true;
        p.name = "カスタム";
        juce::Component::SafePointer<MidiTab> safe (this);
        juce::MessageManager::callAsync ([safe, p] { if (safe != nullptr) { safe->ctx.midi.setLedProfile (p); safe->loadLed(); } });
    }

    void rebuild()
    {
        toggles.clear();
        for (auto& info : ctx.midi.availableInputs())
        {
            auto t = std::make_unique<juce::ToggleButton> (info.name);
            t->setToggleState (ctx.midi.isInputEnabled (info.name), juce::dontSendNotification);
            auto name = info.name;
            auto* raw = t.get();
            t->onClick = [this, name, raw] { ctx.midi.setInputEnabled (name, raw->getToggleState()); };
            addAndMakeVisible (*t);
            toggles.push_back (std::move (t));
        }
        outBox.clear (juce::dontSendNotification);
        outBox.addItem ("なし", 1);
        int id = 2;
        for (auto& info : ctx.midi.availableOutputs())
        {
            outBox.addItem (info.name, id);
            if (info.name == ctx.midi.getFeedbackOutput()) outBox.setSelectedId (id, juce::dontSendNotification);
            ++id;
        }
        if (outBox.getSelectedId() == 0) outBox.setSelectedId (1, juce::dontSendNotification);
        resized();
    }

    void resized() override
    {
        auto r = beginLayout();
        auto top = section (r, inH);
        refresh.setBounds (top.removeFromRight (110).withSizeKeepingCentre (110, 26));
        for (auto& t : toggles) option (r, *t);
        if (toggles.empty()) noDevices = r.removeFromTop (28);
        r.removeFromTop (4);
        option (r, faderTop);
        section (r, feedbackH);
        labelled (r, outL, outBox);
        section (r, ledH);
        labelled (r, ledL, ledBox);
        auto caps = r.removeFromTop (18).withTrimmedLeft (kLabelWidth);
        auto vals = r.removeFromTop (26).withTrimmedLeft (kLabelWidth);
        const int w = juce::jmin (78, caps.getWidth() / 8);
        for (auto& f : fields)
        {
            f.caption.setBounds (caps.removeFromLeft (w));
            f.value.setBounds (vals.removeFromLeft (w).reduced (4, 0));
        }
    }

    void paint (juce::Graphics& g) override
    {
        SettingsPage::paint (g);
        if (toggles.empty())
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (12.5f));
            g.drawText ("MIDI入力デバイスが見つかりません。", noDevices, juce::Justification::centredLeft);
        }
    }

private:
    UiContext& ctx;
    juce::Label outL { {}, "出力" };
    juce::ComboBox outBox;
    juce::TextButton refresh { "更新" };
    juce::ToggleButton faderTop { "MIDIフェーダーを0 dBで止める（+12 dBではなく）" };
    Heading inH, feedbackH, ledH;
    juce::Rectangle<int> noDevices;
    std::vector<std::unique_ptr<juce::ToggleButton>> toggles;
    juce::Label ledL { {}, "プロファイル" };
    juce::ComboBox ledBox;
    struct NumField { juce::Label caption, value; };
    std::array<NumField, 8> fields;
};

//==============================================================================
class PluginTab final : public SettingsPage, private juce::Timer, private juce::Thread
{
public:
    explicit PluginTab (UiContext& c) : juce::Thread ("Plugin scan"), ctx (c)
    {
        addHeading (pathsH, "VST3検索フォルダー", "1行に1フォルダーを指定します。スキャンでは、これらのフォルダーと"
                                                   "そのサブフォルダー内のVST3プラグインを探します。スキャン中にクラッシュしたプラグインは自動的にブラックリストに入ります。");
        addAndMakeVisible (paths);
        paths.setMultiLine (true);
        paths.setReturnKeyStartsNewLine (true);
        paths.setFont (theme::font (13.0f));
        paths.setText (ctx.engine.pluginHost.getSearchPaths().joinIntoString ("\n"));
        addAndMakeVisible (scan);
        addAndMakeVisible (bar);
        addAndMakeVisible (status); styleLabel (status);
        scan.onClick = [this]
        {
            if (isThreadRunning()) { cancel = true; return; }
            ctx.engine.pluginHost.setSearchPaths (juce::StringArray::fromLines (paths.getText()));
            cancel = false;
            progress = 0.0;
            startThread();
            startTimerHz (10);
            scan.setButtonText ("キャンセル");
        };
        updateStatus();
    }

    ~PluginTab() override { cancel = true; stopThread (10000); }

    void resized() override
    {
        auto r = beginLayout();
        section (r, pathsH);
        paths.setBounds (r.removeFromTop (110).withWidth (juce::jmin (kMaxWidth, r.getWidth())));
        r.removeFromTop (12);
        auto row = r.removeFromTop (32);
        scan.setBounds (row.removeFromLeft (160));
        row.removeFromLeft (12);
        bar.setBounds (row.withHeight (22).withY (row.getY() + 5).withWidth (juce::jmin (kMaxWidth - 172, row.getWidth())));
        r.removeFromTop (10);
        status.setBounds (r.removeFromTop (40));
    }

private:
    void run() override
    {
        ctx.engine.pluginHost.scan ([this] (float p, const juce::String& name)
        {
            progress = p;
            const juce::ScopedLock sl (nameLock);
            current = name;
        }, cancel);
    }

    void timerCallback() override
    {
        {
            const juce::ScopedLock sl (nameLock);
            status.setText ("スキャン中: " + current, juce::dontSendNotification);
        }
        if (! isThreadRunning())
        {
            stopTimer();
            scan.setButtonText ("プラグインをスキャン");
            progress = 1.0;
            updateStatus();
        }
    }

    void updateStatus()
    {
        status.setText (juce::String (ctx.engine.pluginHost.known.getNumTypes()) + " 件のプラグインが認識されています。スキャン中にクラッシュしたプラグインは"
                        "自動的にブラックリストに入ります。", juce::dontSendNotification);
    }

    UiContext& ctx;
    Heading pathsH;
    juce::TextEditor paths;
    juce::TextButton scan { "プラグインをスキャン" };
    double progress = 0.0;
    juce::ProgressBar bar { progress };
    juce::Label status;
    std::atomic<bool> cancel { false };
    juce::CriticalSection nameLock;
    juce::String current;
};

//==============================================================================
/** Import of a Voicemeeter settings XML (part of the Backup & Transfer tab). */
class VoicemeeterSection final : public juce::Component
{
public:
    VoicemeeterSection (UiContext& c, std::function<void()> changed) : ctx (c), onChanged (std::move (changed))
    {
        addAndMakeVisible (title);
        title.setText ("VOICEMEETERからインポート", juce::dontSendNotification);
        title.setFont (theme::font (12.0f, true));
        title.setColour (juce::Label::textColourId, theme::textDim);
        title.setBorderSize ({});
        addAndMakeVisible (hint);
        hint.setText ("Voicemeeterからインポート\nVoicemeeter（Potato）の設定XML（Voicemeeter: Menu -> Save Settings）を読み込み、"
                      "デバイス、ASIOチャンネルパッチ、名前、ルーティング、フェーダー、EQ、ゲート、コンプレッサー、デノイザー、"
                      "MIDIマッピングを引き継ぎます。\n\nASIOドライバーを解放するため、先にVoicemeeterを閉じてください。現在のHydra設定は置き換えられます。");
        addAndMakeVisible (files);
        addAndMakeVisible (browse);
        addAndMakeVisible (import);
        addAndMakeVisible (report);
        report.setMultiLine (true);
        report.setReadOnly (true);
        report.setFont (theme::mono (12.0f));

        // Looking through Documents can take long (OneDrive): in the background, the window opens at once.
        files.setTextWhenNothingSelected ("ドキュメントでVoicemeeter設定を探しています...");
        juce::Component::SafePointer<VoicemeeterSection> safe (this);
        juce::Thread::launch ([safe]
        {
            auto found = VoicemeeterImport::findCandidates();
            juce::StringArray names;
            for (auto& f : found) names.add (f.getFileName() + "   (" + f.getLastModificationTime().formatted ("%d.%m.%Y %H:%M") + ")");
            juce::MessageManager::callAsync ([safe, found, names]
            {
                if (safe != nullptr) safe->addFound (found, names);
            });
        });

        browse.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser> ("Voicemeeter設定", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.xml");
            chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this] (const juce::FileChooser& fc)
            {
                const auto f = fc.getResult();
                if (! f.existsAsFile()) return;
                candidates.add (f);
                files.addItem (f.getFileName(), candidates.size());
                files.setSelectedId (candidates.size(), juce::dontSendNotification);
            });
        };

        import.onClick = [this]
        {
            const int i = files.getSelectedId() - 1;
            if (! juce::isPositiveAndBelow (i, candidates.size())) return;
            if (ctx.session != nullptr) { ctx.session->saveDefault(); ctx.session->backup ("before-voicemeeter-import"); }
            const auto result = VoicemeeterImport::run (candidates[i], ctx.engine, ctx.midi, true);
            report.setText (result.report.joinIntoString ("\n"), false);
            report.setVisible (true);
            if (onChanged) onChanged();
        };
        report.setVisible (false);   // shown after an import
    }

    void resized() override
    {
        auto r = getLocalBounds();
        title.setBounds (r.removeFromTop (22));
        placeInfoAfter (hint, title);
        r.removeFromTop (8);
        auto row = r.removeFromTop (30);
        import.setBounds (row.removeFromRight (120));
        row.removeFromRight (8);
        browse.setBounds (row.removeFromRight (100));
        row.removeFromRight (8);
        files.setBounds (row);
        r.removeFromTop (12);
        report.setBounds (r);
    }

private:
    void addFound (const juce::Array<juce::File>& found, const juce::StringArray& names)
    {
        const bool hadSelection = files.getSelectedId() != 0;   // a file chosen with Browse meanwhile stays selected
        for (int i = 0; i < found.size(); ++i)
        {
            candidates.add (found[i]);
            files.addItem (names[i], candidates.size());
        }
        if (! hadSelection && ! found.isEmpty()) files.setSelectedId (candidates.size() - found.size() + 1, juce::dontSendNotification);
        if (candidates.isEmpty()) files.setTextWhenNothingSelected ("ドキュメントにVoicemeeter XMLが見つかりません。「参照」を使ってください");
    }

    UiContext& ctx;
    std::function<void()> onChanged;
    juce::Label title;
    InfoButton hint;
    juce::ComboBox files;
    juce::TextButton browse { "参照..." }, import { "インポート" };
    juce::TextEditor report;
    juce::Array<juce::File> candidates;
    std::unique_ptr<juce::FileChooser> chooser;
};

//==============================================================================
/** Export / import of the complete settings, restore of automatic backups and the Voicemeeter import. */
class BackupTab final : public SettingsPage
{
public:
    BackupTab (UiContext& c, std::function<void()> replaced, std::function<void()> engineChanged)
        : ctx (c), onReplaced (std::move (replaced)),
          voicemeeter (c, [this, engineChanged]
          {
              reloadList();   // the import made a backup first
              if (engineChanged) engineChanged();
          })
    {
        addAndMakeVisible (voicemeeter);
        addAndMakeVisible (status); styleLabel (status); status.setJustificationType (juce::Justification::topLeft);
        addHeading (exportH, "設定のエクスポート / インポート",
                    "すべて（デバイス、ルーティング、名前、フェーダー、EQ、ダイナミクス、デノイザー、プラグイン、MIDIマップ、"
                    "キーボードショートカット）を1つのファイルに保存します。別のPCへの移行や、アップデート前の保管などに使えます。");
        addHeading (backupH, "自動バックアップ",
                    "Hydraは、起動時とインポート前に毎回設定のコピーを保持します（最新"
                    + juce::String (Session::kMaxBackups) + "件）。読み取れない設定ファイルが上書きされることはありません。");
        addHeading (vmH, {});   // only the line above the Voicemeeter import (it has its own title)
        for (auto* b : { &exportButton, &importButton, &restoreButton, &folderButton }) addAndMakeVisible (b);
        addAndMakeVisible (backups);

        exportButton.onClick = [this] { exportSettings(); };
        importButton.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser> ("Hydra設定をインポート", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.xml");
            chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                  [this] (const juce::FileChooser& fc) { if (fc.getResult().existsAsFile()) confirmAndLoad (fc.getResult()); });
        };
        restoreButton.onClick = [this]
        {
            const int i = backups.getSelectedId() - 1;
            if (juce::isPositiveAndBelow (i, files.size())) confirmAndLoad (files[i]);
        };
        folderButton.onClick = [this]
        {
            if (ctx.session != nullptr) { ctx.session->backupDir().createDirectory(); ctx.session->backupDir().startAsProcess(); }
        };
        reloadList();
    }

    void visibilityChanged() override { if (isVisible()) reloadList(); }

    void resized() override
    {
        auto r = beginLayout();
        section (r, exportH);
        auto row = r.removeFromTop (30);
        exportButton.setBounds (row.removeFromLeft (180));
        row.removeFromLeft (10);
        importButton.setBounds (row.removeFromLeft (180));
        section (r, backupH);
        row = r.removeFromTop (30).withWidth (juce::jmin (kMaxWidth + 100, r.getWidth()));
        folderButton.setBounds (row.removeFromRight (130));
        row.removeFromRight (8);
        restoreButton.setBounds (row.removeFromRight (120));
        row.removeFromRight (8);
        backups.setBounds (row);
        r.removeFromTop (6);
        status.setBounds (r.removeFromTop (36));
        // The Voicemeeter import has its own title: only the line above it (the section's title row is skipped).
        section (r, vmH);
        voicemeeter.setBounds (r.withTop (r.getY() - 30).withWidth (juce::jmin (kMaxWidth + 100, r.getWidth())));
    }

private:
    void reloadList()
    {
        backups.clear (juce::dontSendNotification);
        files.clear();
        if (ctx.session == nullptr) return;
        for (auto& f : ctx.session->listBackups())
        {
            files.add (f);
            // session_2026-10-13_20-30-05-123_start.xml -> "13.10.2026  20:30:05      start"
            const auto n = f.getFileNameWithoutExtension().fromFirstOccurrenceOf ("session_", false, false);
            const auto d = n.substring (0, 10), t = n.substring (11, 19).replaceCharacter ('-', ':');
            const auto reason = n.fromFirstOccurrenceOf (n.substring (11, 19), false, false).fromFirstOccurrenceOf ("_", false, false);
            backups.addItem (d.substring (8, 10) + "." + d.substring (5, 7) + "." + d.substring (0, 4) + "  " + t
                             + "      " + reason.replaceCharacter ('-', ' '), files.size());
        }
        if (files.isEmpty()) backups.setTextWhenNothingSelected ("バックアップはまだありません");
        else backups.setSelectedId (1, juce::dontSendNotification);
        restoreButton.setEnabled (! files.isEmpty());
    }

    void exportSettings()
    {
        const auto name = "Hydra Settings " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d") + ".xml";
        chooser = std::make_unique<juce::FileChooser> ("Hydra設定をエクスポート",
                                                       juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile (name), "*.xml");
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
                              [this] (const juce::FileChooser& fc)
        {
            auto f = fc.getResult();
            if (f == juce::File() || ctx.session == nullptr) return;
            if (! f.hasFileExtension ("xml")) f = f.withFileExtension ("xml");
            const bool ok = ctx.session->exportTo (f);
            status.setText (ok ? "エクスポート先: " + f.getFullPathName() : "エクスポート失敗: 書き込めません: " + f.getFullPathName(),
                            juce::dontSendNotification);
        });
    }

    void confirmAndLoad (const juce::File& f)
    {
        if (ctx.session == nullptr) return;
        if (! Session::isSessionFile (f))
        {
            status.setText (f.getFileName() + " はHydra Mixerの設定ファイルではありません。何も変更されていません。", juce::dontSendNotification);
            return;
        }
        juce::Component::SafePointer<BackupTab> safe (this);
        dialog::confirm (this, dialog::Kind::warning, "設定を読み込みますか?",
            "現在の設定をすべて次で置き換えます:\n" + f.getFullPathName() + "\n\n現在の設定は先にバックアップされます。",
            "読み込む", [safe, f]
            {
                if (safe == nullptr) return;
                juce::String err;
                const bool ok = safe->ctx.session->importFrom (f, err);
                safe->status.setText (ok ? "読み込みました: " + f.getFileName() + "  （以前の設定はバックアップ一覧にあります）" : err,
                                      juce::dontSendNotification);
                safe->reloadList();
                if (ok && safe->onReplaced) safe->onReplaced();
            });
    }

    UiContext& ctx;
    std::function<void()> onReplaced;
    juce::Label status;
    Heading exportH, backupH, vmH;
    juce::TextButton exportButton { "設定をエクスポート..." }, importButton { "設定をインポート..." },
                     restoreButton { "復元" }, folderButton { "フォルダーを開く" };
    juce::ComboBox backups;
    juce::Array<juce::File> files;
    std::unique_ptr<juce::FileChooser> chooser;
    VoicemeeterSection voicemeeter;
};

//==============================================================================
class CablesTab final : public SettingsPage, private juce::Timer
{
public:
    CablesTab (UiContext& c, std::function<void()> changed) : ctx (c), onChanged (std::move (changed))
    {
        addHeading (vacH, "Virtual Audio Cable",
                    "HydraはVirtual Audio Cableを自らセットアップします。仮想ケーブルを使う各入力またはバスには、専用のケーブルが割り当てられます"
                    "（デバイスピッカー > 仮想ケーブル）。ケーブルを追加または削除するとドライバーが再起動します。", false);
        addHeading (cablesH, "検出された仮想ケーブル",
                    "専用ドライバーなしのソフトウェア入力:\n"
                    "  1) アプリごとのキャプチャ: ストリップのソースメニューで \"アプリケーション\" を選びます（例: Spotify.exe）。"
                    "どのアプリでも使え、インストールは不要です。アプリの音が二重に聞こえないよう、その出力を"
                    "Windows（設定 > サウンド > 音量ミキサー）で、聞いていないデバイスに設定してください。\n"
                    "  2) 仮想ケーブル（署名済みドライバー、Secure Bootはオンのまま）: 無料のVB-Cable（vb-audio.com/Cable、"
                    "A+B / C+Dで最大5本）またはVirtual Audio Cable（vac.muzychenko.net、本数無制限。Hydraがケーブルを追加します）。"
                    "アプリはケーブルの再生側へ再生し、Hydraは反対側を録音します。仮想バスでは逆になります。");
        addHeading (renameH, "Windowsでの名前",
                    "Hydraは、使用する各Virtual Audio Cableにチャンネル名を付けます（\"Hydra In 2 - Discord\"、\"Hydra Out 1\"）。"
                    "そのため、アプリではケーブルがその名前で表示されます。どのチャンネルも使わなくなると、ケーブルは元の名前に戻ります。"
                    "その他のデバイス（VB-Cable、Voicemeeter、ハードウェア）の名前は変わりません。\n\n"
                    "名前の変更には管理者権限が必要です。\"確認せずに名前を変更\" を使うと、Windowsの確認は一度だけになります。", false);
        addAndMakeVisible (list);
        list.setMultiLine (true);
        list.setReadOnly (true);
        list.setFont (theme::mono (12.0f));
        addAndMakeVisible (refresh);
        addAndMakeVisible (assign);
        refresh.onClick = [this] { ctx.engine.rescanDevices(); update(); };
        assign.onClick = [this] { autoAssign(); };
        assign.setTooltip ("'Hydra Virtual'プレースホルダーを指したままのすべての入力／仮想バスに、次の空きケーブルを割り当てます");

        // Virtual Audio Cable: Hydra sets the number of cables itself (VacCables)
        addChildComponent (vacState); styleLabel (vacState);
        vacState.setJustificationType (juce::Justification::topLeft);
        addChildComponent (vacAdd);
        addChildComponent (vacRemove);
        addChildComponent (vacManage);
        addChildComponent (vacDirect);
        vacDirect.setButtonText ("ケーブルを直接接続する（Kernel Streaming、ケーブルのクロックをマスターに同期）");
        vacDirect.setTooltip ("HydraはWindowsを経由せず、Virtual Audio Cableのドライバーバッファーを直接読み書きし、"
                              "ケーブルのクロックをマスターに合わせます。リサンプリングがなく、レイテンシーとCPU使用量が減ります。"
                              "アプリは通常どおりケーブルを使えます。オフ: 他のWindowsデバイスと同様にWASAPIを使います。");
        vacDirect.setToggleState (ctx.session == nullptr || ctx.session->prefs.vacDirect, juce::dontSendNotification);
        addChildComponent (vacHide);
        vacHide.setButtonText ("Hydraが使う側を他のアプリから隠す");
        vacHide.setTooltip ("\"Line 1\" の入力はケーブルの録音側を録音します。その場合、WindowsではLine 1は再生デバイスとしてのみ表示され、"
                            "アプリはそこへ再生することしかできません（バスの場合は録音デバイスとしてのみ表示）。直接接続が必要です。"
                            "どのチャンネルもケーブルを使わなくなったとき、またはこれをオフにしたときに再び表示されます。");
        vacHide.setToggleState (ctx.session == nullptr || ctx.session->prefs.vacHideOwnSide, juce::dontSendNotification);
        addChildComponent (vacHideUnused);
        vacHideUnused.setButtonText ("チャンネルが使うまで未使用のケーブルを隠す");
        vacHideUnused.setTooltip ("Hydraのどのチャンネルも使っていないケーブルは、Windowsで両側とも隠されるため、アプリには"
                                  "Hydraがセットアップしたケーブルだけが見えます。アプリが現在ストリーミング中のケーブルは表示されたままです。Hydraの"
                                  "デバイスピッカーには引き続き表示されます。直接接続が必要です。");
        vacHideUnused.setToggleState (ctx.session == nullptr || ctx.session->prefs.vacHideUnused, juce::dontSendNotification);
        addChildComponent (vacAutoName);
        vacAutoName.setButtonText ("ケーブルにチャンネル名を付ける（\"Hydra In 2\"、\"Hydra Out 1\"）");
        vacAutoName.setTooltip ("入力が録音するケーブルはWindowsで \"Hydra In <入力番号>\" と呼ばれ、バスが再生するケーブルは"
                                "\"Hydra Out <仮想バス番号>\" と呼ばれます（ハードウェアバス: \"Hydra Out H1\"）。どのチャンネルも使わなくなると元の名前に戻ります。"
                                "名前の変更には管理者権限が必要です（下の \"確認せずに名前を変更\" を参照）。");
        vacAutoName.setToggleState (ctx.session == nullptr || ctx.session->prefs.vacAutoName, juce::dontSendNotification);
        auto bindPref = [this] (juce::ToggleButton& b, bool Session::AppPrefs::* field)
        {
            b.onClick = [this, &b, field]
            {
                if (ctx.session == nullptr) return;
                ctx.session->prefs.*field = b.getToggleState();
                ctx.session->prefsVersion.fetch_add (1);
                if (ctx.prefsChanged) ctx.prefsChanged();
            };
        };
        bindPref (vacHide, &Session::AppPrefs::vacHideOwnSide);
        bindPref (vacHideUnused, &Session::AppPrefs::vacHideUnused);
        bindPref (vacAutoName, &Session::AppPrefs::vacAutoName);
        vacDirect.onClick = [this]
        {
            if (ctx.session == nullptr) return;
            ctx.session->prefs.vacDirect = vacDirect.getToggleState();
            ctx.session->prefsVersion.fetch_add (1);
            if (ctx.prefsChanged) ctx.prefsChanged();
        };
        vacManage.onClick = [this] { if (ctx.openCableManager) ctx.openCableManager(); };
        vacAdd.setTooltip ("ケーブルを1本追加します（\"Line N (Virtual Audio Cable)\"）。ドライバーが再起動し、すべてのケーブルが一時的に消えるため、"
                           "使用中のアプリは再接続が必要になる場合があります。Windowsが管理者権限を求めます。");
        vacRemove.setTooltip ("末尾にある、どのチャンネルも使っておらず、どのアプリも再生／録音していないケーブルを削除します。");
        auto report = [this] (bool, const juce::String& msg) { update (msg); if (onChanged) onChanged(); };
        vacAdd.onClick = [this, report] { if (auto* v = vac()) v->setCount (v->info().numCables + 1, report); };
        vacRemove.onClick = [this, report] { if (auto* v = vac()) v->removeUnused (report); };

        // Names of the cables in Windows (DeviceNamer, only Virtual Audio Cable since 13.11.)
        addChildComponent (renameSilent);
        renameSilent.setButtonText ("確認せずに名前を変更する（設定時にWindowsが一度だけ確認します）");
        renameSilent.setTooltip ("デバイス名の変更には管理者権限が必要です。これをオンにすると、最初の名前変更時に"
                                 "Windowsタスク（\"Hydra Mixer Device Names\"）もセットアップされ、以降の名前変更ではHydraがそのタスクを開始するため、Windowsは"
                                 "再度確認しません。このタスクはオーディオデバイスの名前変更のみを行い、このHydra Mixerを"
                                 "管理者権限で開始します。オフ: タスクは削除され、Windowsは毎回確認します。");
        renameSilent.setToggleState (ctx.session == nullptr || ctx.session->prefs.renameNoPrompt, juce::dontSendNotification);
        renameSilent.onClick = [this]
        {
            if (ctx.session == nullptr) return;
            ctx.session->prefs.renameNoPrompt = renameSilent.getToggleState();
            ctx.session->prefsVersion.fetch_add (1);
            if (! ctx.session->prefs.renameNoPrompt && ctx.session->deviceNamer != nullptr) ctx.session->deviceNamer->removeTask();
            if (ctx.prefsChanged) ctx.prefsChanged();
        };
        addChildComponent (renameStatus);
        renameStatus.setMultiLine (true);
        renameStatus.setReadOnly (true);
        renameStatus.setFont (theme::mono (12.0f));
        update();
        updateVac();
        startTimer (500);
    }

    void resized() override
    {
        // Virtual Audio Cable with its names in Windows (when installed) | detected cables
        auto r = beginLayout();
        const int width = juce::jmin (kMaxWidth + 160, r.getWidth());
        if (vacState.isVisible())
        {
            section (r, vacH);
            auto v = r.removeFromTop (36);
            vacManage.setBounds (v.removeFromRight (140).withSizeKeepingCentre (140, 30));
            v.removeFromRight (8);
            vacRemove.setBounds (v.removeFromRight (190).withSizeKeepingCentre (190, 30));
            v.removeFromRight (8);
            vacAdd.setBounds (v.removeFromRight (120).withSizeKeepingCentre (120, 30));
            v.removeFromRight (12);
            vacState.setBounds (v);
            r.removeFromTop (6);
            for (auto* b : { &vacDirect, &vacHide, &vacHideUnused }) option (r, *b);
            section (r, renameH);
            option (r, vacAutoName);
            option (r, renameSilent);
            r.removeFromTop (4);
            renameStatus.setBounds (r.removeFromTop (56).withWidth (width));
        }
        auto top = section (r, cablesH);
        assign.setBounds (top.removeFromRight (180).withSizeKeepingCentre (180, 26));
        top.removeFromRight (8);
        refresh.setBounds (top.removeFromRight (100).withSizeKeepingCentre (100, 26));
        list.setBounds (r.withHeight (juce::jmax (80, r.getHeight())).withWidth (width));
    }

private:
    VacCables* vac() const { return ctx.session != nullptr ? ctx.session->vacCables : nullptr; }

    void timerCallback() override
    {
        // Asks the VAC driver every 2 s: only while this page is on screen (the settings window stays alive when closed).
        if (! isShowing()) return;
        UiActivity busy ("settings: cables page refresh");
        const auto t = ctx.session != nullptr && ctx.session->deviceNamer != nullptr ? ctx.session->deviceNamer->describe() : juce::String();
        if (t != renameStatus.getText()) renameStatus.setText (t, false);
        updateVac();
    }

    void updateVac()
    {
        auto* v = vac();
        if (v != nullptr && ! v->isBusy() && ++vacTick % 4 == 0) v->refresh();   // every 2 s
        const bool shown = v != nullptr && v->isAvailable();
        if (shown != vacState.isVisible())
        {
            for (auto* c : { (juce::Component*) &vacState, (juce::Component*) &vacAdd, (juce::Component*) &vacRemove, (juce::Component*) &vacManage, (juce::Component*) &vacDirect, (juce::Component*) &vacHide,
                             (juce::Component*) &vacHideUnused, (juce::Component*) &vacAutoName, (juce::Component*) &renameSilent,
                             (juce::Component*) &renameStatus })
                c->setVisible (shown);
            showHeading (vacH, shown);
            showHeading (renameH, shown);
            resized();
            repaint();
        }
        if (! shown) return;
        const auto& i = v->info();
        if (i.numCables != shownCables && ! v->isBusy()) { shownCables = i.numCables; update(); }   // changed in the Cable Manager too
        juce::String t;
        t << i.numCables << (i.numCables == 1 ? " 本のケーブル" : " 本のケーブル") << " - バージョン " << i.version << " (" << i.edition << ")";
        if (i.restartPending) t << " - 再起動待ち";
        if (const auto st = v->status(); st.isNotEmpty()) t << juce::newLine << st;
        if (t != vacState.getText()) vacState.setText (t, juce::dontSendNotification);
        vacAdd.setEnabled (! v->isBusy() && i.edition != "lite" && i.numCables < 256);
        vacRemove.setEnabled (! v->isBusy() && i.numCables > 1);
    }

    void update (const juce::String& extra = {})
    {
        juce::String t;
        const auto cables = findVirtualCables (ctx.engine.getDeviceTypes());
        t << "検出された仮想ケーブル: " << (int) cables.size() << "\n";
        for (auto& c : cables)
            t << "  " << c.label.paddedRight (' ', 18) << "  再生: " << c.playbackName << "\n"
              << "  " << juce::String().paddedRight (' ', 18) << "  録音: " << c.recordingName << "\n";
        if (cables.empty()) t << "  （なし - VB-CableまたはVirtual Audio Cableをインストールしてから「更新」を押してください）\n";
        if (extra.isNotEmpty()) t << "\n" << extra;
        list.setText (t, false);
    }

    void autoAssign()
    {
        auto& eng = ctx.engine;
        const auto cables = findVirtualCables (eng.getDeviceTypes());
        auto inUse = [&] (const VirtualCable& c)
        {
            for (auto& s : eng.inputs) if (s.source.deviceName == c.recordingName || s.source.deviceName == c.playbackName) return true;
            for (auto& b : eng.buses)  if (b.output.deviceName == c.recordingName || b.output.deviceName == c.playbackName) return true;
            return false;
        };
        auto nextFree = [&] () -> const VirtualCable*
        {
            for (auto& c : cables) if (! inUse (c)) return &c;
            return nullptr;
        };

        juce::StringArray rep;
        for (int i = 0; i < kMaxInputs; ++i)
        {
            auto& s = eng.inputs[(size_t) i];
            if (! eng.isInputActive (i) || s.source.kind != IoTarget::Kind::Virtual) continue;
            const auto* c = nextFree();
            if (c == nullptr) { rep.add ("入力" + juce::String (i + 1) + " \"" + s.name + "\": 空きケーブルがありません"); continue; }
            IoTarget t; t.kind = IoTarget::Kind::Device; t.typeName = "Windows Audio (Low Latency Mode)"; t.deviceName = c->recordingName;
            eng.setInputSource (i, t);
            rep.add ("入力" + juce::String (i + 1) + " \"" + s.name + "\": アプリの再生先は \"" + c->playbackName + "\"");
        }
        for (int b = kMaxHwBuses; b < kMaxBuses; ++b)
        {
            auto& bus = eng.buses[(size_t) b];
            if (! eng.isBusActive (b) || bus.output.kind != IoTarget::Kind::Virtual) continue;
            const auto* c = nextFree();
            if (c == nullptr) { rep.add (busLabel (b) + ": 空きケーブルがありません"); continue; }
            IoTarget t; t.kind = IoTarget::Kind::Device; t.typeName = "Windows Audio (Low Latency Mode)"; t.deviceName = c->playbackName;
            eng.setBusOutput (b, t);
            rep.add (busLabel (b) + ": アプリ（Discord、OBSなど）の録音元は \"" + c->recordingName + "\"");
        }
        if (rep.isEmpty()) rep.add ("割り当てるものがありません。'Hydra Virtual'プレースホルダーを指す入力／仮想バスがありません。");
        update (rep.joinIntoString ("\n"));
        if (onChanged) onChanged();
    }

    UiContext& ctx;
    std::function<void()> onChanged;
    Heading vacH, cablesH, renameH;
    juce::TextEditor list;
    juce::ToggleButton renameSilent;
    juce::TextEditor renameStatus;
    juce::TextButton refresh { "更新" }, assign { "ケーブルを自動割り当て" };
    juce::Label vacState;
    juce::TextButton vacAdd { "+ ケーブルを追加" }, vacRemove { "未使用のケーブルを削除" }, vacManage { "ケーブルを管理..." };
    juce::ToggleButton vacDirect, vacHide, vacHideUnused, vacAutoName;
    int vacTick = 0, shownCables = -1;
};

//==============================================================================
/** Hydra Link pairing: the connected devices (Remove) and the ones found in the network (Connect). */
class LinkDevices final : public juce::Component
{
public:
    static constexpr int kRow = 40;

    /** Rebuilds the rows when something changed. True if the number of rows changed (the page lays out again). */
    bool refresh()
    {
        auto& hub = net::Hub::get();
        std::vector<Row> next;
        const auto peers = hub.isRunning() ? hub.getPeers() : std::vector<net::PeerInfo>();
        const bool openMode = hub.getConfig().password.isNotEmpty();
        auto kindText = [] (net::DeviceKind k) { return k == net::DeviceKind::phone ? juce::String ("スマートフォン") : juce::String ("コンピューター"); };
        for (auto& t : hub.getTrusted())
        {
            Row r { t.name, {}, t.id, 2, false };
            auto on = std::find_if (peers.begin(), peers.end(), [&] (const net::PeerInfo& p) { return p.deviceId == t.id; });
            r.online = on != peers.end();
            r.detail = kindText (t.kind) + "、接続済み" + (r.online ? " - " + on->address : juce::String (" - 現在ネットワーク上にありません"));
            next.push_back (r);
        }
        for (auto& p : peers)
        {
            if (p.name.isEmpty() || (p.deviceId != 0 && hub.isTrusted (p.deviceId))) continue;
            Row r { p.name, {}, p.deviceId, 1, true };
            if (p.deviceId == 0)    { r.action = 0; r.detail = "古いHydraです。接続するには更新してください"; }
            else if (openMode)      { r.action = 0; r.detail = kindText (p.kind) + " - " + p.address + "、ネットワークパスワードで接続済み"; }
            else switch (p.pairing)
            {
                case net::PairState::asking:   r.action = 3; r.detail = "応答待ち: " + p.name + " ..."; break;
                case net::PairState::denied:   r.detail = "拒否されました: " + p.name + "（数分後に再度リクエストできます）"; break;
                case net::PairState::noAnswer: r.detail = "応答がありません: " + p.name; break;
                default:                       r.detail = kindText (p.kind) + " - " + p.address + "、未接続"; break;
            }
            next.push_back (r);
        }
        if (next == rows) return false;
        const bool countChanged = next.size() != rows.size();
        rows = std::move (next);
        buttons.clear();
        for (auto& r : rows)
        {
            auto* b = buttons.add (new juce::TextButton (r.action == 2 ? "削除" : r.action == 3 ? "リクエスト中 ..." : "接続"));
            addChildComponent (b);
            b->setVisible (r.action != 0);
            b->setEnabled (r.action == 1 || r.action == 2);
            const auto id = r.id;
            const auto name = r.name;
            if (r.action == 1) b->onClick = [name] { net::Hub::get().requestPairing (name); };
            if (r.action == 2)
                b->onClick = [this, id, name]
                {
                    dialog::confirm (this, dialog::Kind::warning, "削除しますか: " + name + "?",
                                     name + " はこのHydraへ音声を送信したり、このHydraから音声を受け取ったりできなくなります（相手にも通知されます）。"
                                     "再接続には新たな確認が必要です。",
                                     "削除", [id] { net::Hub::get().forget (id); });
                };
        }
        resized();
        repaint();
        return countChanged;
    }

    int wantedHeight() const { return rows.empty() ? 30 : (int) rows.size() * kRow; }

    void paint (juce::Graphics& g) override
    {
        if (rows.empty())
        {
            g.setColour (theme::textDim);
            g.setFont (theme::font (12.5f));
            g.drawText (net::Hub::get().isRunning() ? "ネットワーク内に他のHydraやスマートフォンはまだ見つかりません。"
                                                    : "他のデバイスを見つけるには、Hydra Linkをオンにしてください。",
                        getLocalBounds(), juce::Justification::centredLeft);
            return;
        }
        for (size_t i = 0; i < rows.size(); ++i)
        {
            auto r = juce::Rectangle<int> (0, (int) i * kRow, getWidth(), kRow);
            g.setColour ((i & 1) ? theme::panel : theme::panel2);
            g.fillRect (r);
            r = r.reduced (10, 3);
            const auto& row = rows[i];
            g.setColour (row.action == 2 && row.online ? theme::good : theme::textFaint);
            g.fillEllipse (r.removeFromLeft (8).withSizeKeepingCentre (8, 8).toFloat());
            r.removeFromLeft (10);
            r.removeFromRight (110);
            g.setColour (theme::text);
            g.setFont (theme::font (13.0f, true));
            g.drawText (row.name, r.withHeight (r.getHeight() / 2 + 2), juce::Justification::bottomLeft, true);
            g.setColour (theme::textDim);
            g.setFont (theme::font (11.5f));
            g.drawText (row.detail, r.withTrimmedTop (r.getHeight() / 2 + 2), juce::Justification::topLeft, true);
        }
    }

    void resized() override
    {
        for (int i = 0; i < buttons.size(); ++i)
            buttons[i]->setBounds (getWidth() - 106, i * kRow + 7, 96, kRow - 14);
    }

private:
    struct Row
    {
        juce::String name, detail;
        uint64_t id = 0;
        int action = 0;   // 0 none, 1 connect, 2 remove, 3 asking
        bool online = false;
        bool operator== (const Row&) const = default;
    };
    std::vector<Row> rows;
    juce::OwnedArray<juce::TextButton> buttons;
};

//==============================================================================
/** Hydra Link: audio between computers (engine/NetLink.h). */
class NetworkTab final : public SettingsPage, private juce::Timer
{
public:
    explicit NetworkTab (UiContext& c) : ctx (c)
    {
        addHeading (linkH, "Hydra Link",
                    "異なるコンピューター上のHydra同士で音声を送受信します。送信側のコンピューターでは、仮想バスの出力として"
                    "\"ネットワーク\" を選び、受信側では入力のソースとして \"ネットワーク\" を選びます。そのコンピューターが受信するすべての"
                    "ストリームがそこに表示されます。\n\n"
                    "ローカルネットワーク内では、音声は非圧縮で送られます（最低レイテンシー、1ストリームあたり約2.3 Mbit/s）。その外側では"
                    "（インターネット、VPN）Opusで約128 kbit/sに圧縮されます。Hydraがネットワークを使えるかどうか、Windowsが一度確認する場合があります。");
        addHeading (secH, "パスワード",
                    "パスワードがない場合、Hydra Linkはローカルネットワーク（自宅／スタジオのネットワーク）内のコンピューターとのみ通信し、"
                    "音声は暗号化されません。\n\n"
                    "パスワードがある場合、すべてが暗号化され（AES-256）、同じパスワードを持つHydra同士だけが互いに受信できます。"
                    "これはローカルネットワーク外の通信に必要です。すべてのコンピューターで同じパスワードを使ってください。");
        addHeading (peersH, "他のコンピューター",
                    "同じローカルネットワーク内のHydraは自動的に互いを見つけます。その他（Tailscaleや"
                    "ZeroTierなどのVPN経由、またはインターネット経由）は、ここにアドレスを1行に1つ指定する必要があります: \"100.101.102.103\" または"
                    "\"studio.example.com:6980\" の形式です。インターネット経由の場合、受信側はルーターでUDPポートを転送する必要があります"
                    "（VPNでは転送は不要です）。");
        addHeading (devicesH, "デバイス",
                    "他のHydraやスマートフォン（Hydra Linkアプリ）は一度接続します。一方がリクエストし、他方が確認すると、両方がそれを記憶します。"
                    "音声は接続済みのデバイスからのみ受け取ります。仮想バスの出力としてHydraを選ぶと自動的にリクエストされ、"
                    "\"接続\" を押すとすぐにリクエストされます。許可されたスマートフォンはミキサーも操作できます。\n\n"
                    "ネットワークパスワードがある場合、そのパスワードを持つすべてのHydraが接続済みとして扱われます。");
        addHeading (heardH, "ネットワーク上");
        addAndMakeVisible (devices);

        addAndMakeVisible (enabled);
        enabled.setButtonText ("ネットワーク経由で音声を送受信する");
        enabled.setToggleState (prefs().netEnabled, juce::dontSendNotification);
        enabled.onClick = [this] { prefs().netEnabled = enabled.getToggleState(); changed(); };

        for (auto* l : { &nameL, &portL, &passwordL }) { addAndMakeVisible (l); styleLabel (*l); }
        addAndMakeVisible (status);
        styleLabel (status, false);

        auto field = [this] (juce::TextEditor& e, const juce::String& text, std::function<void()> commit)
        {
            addAndMakeVisible (e);
            e.setText (text, false);
            e.onReturnKey = commit;
            e.onFocusLost = commit;
        };
        field (name, prefs().netName, [this]
        {
            const auto v = name.getText().trim();
            if (v != prefs().netName) { prefs().netName = v; changed(); }
        });
        name.setTextToShowWhenEmpty (net::Hub::computerName(), theme::textDim);
        name.setTooltip ("他のコンピューターにこのコンピューターが表示される名前（空欄: Windowsのコンピューター名）");
        field (port, prefs().netPort != net::kDefaultPort ? juce::String (prefs().netPort) : juce::String(), [this]
        {
            const int v = port.getText().trim().isEmpty() ? net::kDefaultPort : juce::jlimit (1, 65535, port.getText().getIntValue());
            if (v != prefs().netPort) { prefs().netPort = v; changed(); }
        });
        port.setInputRestrictions (5, "0123456789");
        port.setTextToShowWhenEmpty (juce::String (net::kDefaultPort), theme::textDim);
        port.setTooltip ("UDPポート（互いを見つけられるよう、すべてのコンピューターで同じにします）");
        field (password, prefs().netPassword, [this]
        {
            if (password.getText() != prefs().netPassword) { prefs().netPassword = password.getText(); changed(); }
        });
        password.setPasswordCharacter ((juce::juce_wchar) 0x2022);
        password.setTextToShowWhenEmpty ("なし: ローカルネットワークのみ、暗号化なし", theme::textDim);
        password.setTooltip ("Windowsアカウント用に暗号化して保存されます（別のコンピューターやアカウントでは再度入力してください）");

        addAndMakeVisible (peers);
        peers.setMultiLine (true, false);
        peers.setReturnKeyStartsNewLine (true);
        peers.setText (prefs().netPeers.joinIntoString ("\n"), false);
        peers.setTextToShowWhenEmpty ("例: 100.101.102.103 または studio.example.com:6980", theme::textDim);
        peers.onFocusLost = [this]
        {
            auto list = juce::StringArray::fromLines (peers.getText());
            list.trim();
            list.removeEmptyStrings();
            list.removeDuplicates (true);
            if (list != prefs().netPeers) { prefs().netPeers = list; changed(); }
        };

        addAndMakeVisible (heard);
        heard.setMultiLine (true);
        heard.setReadOnly (true);
        heard.setFont (theme::mono (12.0f));
        refresh();
        startTimer (1000);
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, linkH);
        option (r, enabled);
        status.setBounds (r.removeFromTop (22).withWidth (juce::jmin (kMaxWidth + 160, r.getWidth())));
        r.removeFromTop (8);
        labelled (r, nameL, name, 260);
        labelled (r, portL, port, 100);
        section (r, secH);
        labelled (r, passwordL, password, 260);
        section (r, devicesH);
        devices.setBounds (r.removeFromTop (devices.wantedHeight()).withWidth (juce::jmin (kMaxWidth, r.getWidth())));
        section (r, peersH);
        peers.setBounds (r.removeFromTop (58).withWidth (juce::jmin (420, r.getWidth())));
        section (r, heardH);
        heard.setBounds (r.withWidth (juce::jmin (kMaxWidth + 160, r.getWidth())));
    }

private:
    Session::AppPrefs& prefs() { return ctx.session->prefs; }

    void changed()
    {
        ctx.session->prefsVersion.fetch_add (1);
        if (ctx.prefsChanged) ctx.prefsChanged();
        refresh();
    }

    void timerCallback() override
    {
        UiActivity busy ("settings: network page refresh");
        if (isShowing()) refresh();   // the settings window stays alive when closed: only while on screen
    }

    void refresh()
    {
        auto& hub = net::Hub::get();
        const bool on = hub.isRunning();
        juce::String s;
        if (! prefs().netEnabled) s = "オフ: ポートは開いていません。";
        else if (! on)            s = "実行されていません: " + hub.getLastError();
        else
        {
            const auto cfg = hub.getConfig();
            s << "オン、ポート " << cfg.port << "。このコンピューターは \"" << hub.getName() << "\"";
            s << (cfg.password.isNotEmpty() ? "、暗号化されています。" : "、ローカルネットワークのみです。");
        }
        status.setText (s, juce::dontSendNotification);
        status.setColour (juce::Label::textColourId, prefs().netEnabled && ! on ? theme::mute : theme::text);
        if (devices.refresh()) resized();
        for (auto* c : { (juce::Component*) &name, (juce::Component*) &port, (juce::Component*) &password, (juce::Component*) &peers })
            c->setAlpha (prefs().netEnabled ? 1.0f : 0.5f);

        juce::String t;
        t << "このコンピューターのアドレス: " << net::Hub::localAddresses().joinIntoString (", ") << "\n\n";
        if (on)
        {
            const auto list = hub.getPeers();
            t << "Hydra:" << (list.empty() ? "  まだ検出されていません" : "") << "\n";
            for (auto& p : list)
            {
                t << "  " << (p.name.isNotEmpty() ? p.name : juce::String ("（応答なし）")).paddedRight (' ', 22) << "  " << p.address;
                if (p.port != net::kDefaultPort) t << ":" << p.port;
                if (! p.lan) t << "  （ローカルネットワーク外）";
                if (p.name.isEmpty()) t << "  - 到達できないか、パスワードが異なります";
                t << "\n";
            }
            const auto streams = hub.getStreams();
            t << "\nこのコンピューターが受信するストリーム:" << (streams.empty() ? "  なし" : "") << "\n";
            for (auto& st : streams)
            {
                t << "  " << (st.stream + " ← " + st.sender).paddedRight (' ', 34) << "  " << net::codecName (st.codec);
                if (st.codec == net::Codec::opus) t << " " << st.kbps << " kbit/s";
                t << ", " << juce::String (st.rate / 1000.0, 1) << " kHz" << (st.used ? "、使用中" : "") << "\n";
            }
            if (const auto why = hub.getRejectHint(); why.isNotEmpty()) t << "\n拒否されました: " << why << "\n";
        }
        if (t != heard.getText()) heard.setText (t, false);
    }

    UiContext& ctx;
    Heading linkH, secH, peersH, heardH, devicesH;
    LinkDevices devices;
    juce::ToggleButton enabled;
    juce::Label status, nameL { {}, "コンピューター名" }, portL { {}, "ポート" }, passwordL { {}, "ネットワークパスワード" };
    juce::TextEditor name, port, password, peers, heard;
};

//==============================================================================
/** The QR code of the link a phone opens (camera app: scan, tap, connected). */
class QrView final : public juce::Component
{
public:
    void setText (const juce::String& t)
    {
        if (t == text) return;
        text = t;
        code = qr::Code::encode (t.toStdString());
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        if (code.size() == 0) return;
        const int quiet = 3;   // light border in modules (white card around it)
        const int cells = code.size() + 2 * quiet;
        const float cell = std::floor ((float) juce::jmin (getWidth(), getHeight()) / (float) cells);
        const float side = cell * (float) cells;
        const auto area = juce::Rectangle<float> (side, side).withCentre (getLocalBounds().toFloat().getCentre());
        g.setColour (juce::Colours::white);
        g.fillRoundedRectangle (area, cell * 1.5f);
        g.setColour (juce::Colours::black);
        for (int y = 0; y < code.size(); ++y)
            for (int x = 0; x < code.size(); ++x)
                if (code.dark (x, y))
                    g.fillRect (area.getX() + (float) (x + quiet) * cell, area.getY() + (float) (y + quiet) * cell, cell, cell);
    }

private:
    juce::String text;
    qr::Code code;
};

/** Hydra Remote: phones and tablets control Hydra in their browser (remote/RemoteControl.h). */
class RemoteTab final : public SettingsPage, private juce::Timer
{
public:
    explicit RemoteTab (UiContext& c) : ctx (c)
    {
        addHeading (remoteH, "スマートフォンとタブレット",
                    "スマートフォンやタブレットからHydraを操作できます。フェーダー、ミュート、ソロ、ルーティング、SEL、シーンを、ライブメーター付きで操作できます。"
                    "インストールは不要です。スマートフォンで、Hydraが提供するページを開きます。\n\n"
                    "スマートフォンは同じネットワーク（同じルーターのWi-Fi）にある必要があります。カメラアプリでQRコードをスキャンするか、"
                    "ブラウザーでアドレスを開いてアクセスコードを入力してください。Chromeで \"ホーム画面に追加\" を選ぶと、"
                    "アプリのアイコンが作成されます。\n\nHydraがネットワークを使えるかどうか、Windowsが一度確認する場合があります。プライベートネットワークで許可してください。");
        addHeading (codeH, "アクセスコード",
                    "すべてのスマートフォンにこのコードが一度必要です（QRコードに含まれています）。\"新しいコード\" を押すとすべてのスマートフォンが切断され、それぞれ"
                    "新しいコードを入力する必要があります。\n\n接続は暗号化されません（ローカルネットワークのみ）。自宅や"
                    "スタジオで使用し、公共のWi-Fiでは使用しないでください。");
        addHeading (spotifyH, "Spotify",
                    "ダッシュボードでは、Spotifyの検索、プレイリスト・お気に入りの曲・アルバムの閲覧、再生の開始、キューへの追加ができます"
                    "（ウィジェット \"Spotify\"）。再生を開始するにはSpotify Premiumが必要です。\n\n"
                    "Spotifyでは、個人開発者のアプリは少数のアカウントでしか使えないため、自分のアプリを登録します（無料、約5分）:\n"
                    "1. developer.spotify.comで \"Create app\" を押します（Spotifyアカウントでログイン）。\n"
                    "2. 名前と説明: 任意。Redirect URI: http://127.0.0.1:6982/callback。\"Web API\" にチェックを入れます。\n"
                    "3. アプリのクライアントIDをここのフィールドにコピーして、\"ログイン\" を押します。\n"
                    "他の人（最大5人）は、アプリの \"User Management\" にその人のSpotifyメールアドレスを追加すると使えるようになります。\n\n"
                    "Hydraはログイン情報をWindowsユーザー用にのみ保持します。スマートフォンやタブレットに表示されることはありません。");
        addHeading (clientsH, "接続済み");
        for (auto* l : { &spClientL, &spStatus }) { addAndMakeVisible (l); styleLabel (*l, l == &spClientL); }
        addAndMakeVisible (spClient);
        spClient.setFont (theme::mono (13.0f));
        spClient.setTextToShowWhenEmpty ("SpotifyアプリのクライアントID", theme::textDim);
        spClient.setInputRestrictions (64, "0123456789abcdefABCDEF");
        auto commitClient = [this] { if (auto* rc = RemoteControl::get()) rc->getSpotify().setClientId (spClient.getText()); refresh(); };
        spClient.onReturnKey = commitClient;
        spClient.onFocusLost = commitClient;
        addAndMakeVisible (spLogin);
        spLogin.onClick = [this, commitClient]
        {
            auto* rc = RemoteControl::get();
            if (rc == nullptr) return;
            commitClient();
            auto& sp = rc->getSpotify();
            if (sp.getStatus().loggedIn) sp.logout(); else sp.login();
            refresh();
        };
        addAndMakeVisible (spSite);
        spSite.onClick = [] { juce::URL ("https://developer.spotify.com/dashboard").launchInDefaultBrowser(); };
        if (auto* rc = RemoteControl::get()) spClient.setText (rc->getSpotify().getStatus().clientId, false);

        addAndMakeVisible (enabled);
        enabled.setButtonText ("スマートフォンやタブレットからHydraを操作する");
        enabled.setToggleState (prefs().remoteEnabled, juce::dontSendNotification);
        enabled.onClick = [this] { prefs().remoteEnabled = enabled.getToggleState(); changed(); };

        for (auto* l : { &portL, &codeL }) { addAndMakeVisible (l); styleLabel (*l); }
        addAndMakeVisible (status);
        styleLabel (status, false);
        addAndMakeVisible (links);
        styleLabel (links, false);
        links.setFont (theme::mono (14.0f));
        links.setJustificationType (juce::Justification::topLeft);
        addAndMakeVisible (codeText);
        codeText.setFont (theme::mono (22.0f));
        codeText.setColour (juce::Label::textColourId, theme::text);
        addAndMakeVisible (newCode);
        newCode.onClick = [this]
        {
            prefs().remoteCode = remote::Server::newCode();
            changed();
        };
        addAndMakeVisible (port);
        port.setText (prefs().remotePort != remote::kDefaultPort ? juce::String (prefs().remotePort) : juce::String(), false);
        port.setInputRestrictions (5, "0123456789");
        port.setTextToShowWhenEmpty (juce::String (remote::kDefaultPort), theme::textDim);
        port.setTooltip ("スマートフォンが開くページのTCPポート");
        auto commitPort = [this]
        {
            const int v = port.getText().trim().isEmpty() ? remote::kDefaultPort : juce::jlimit (1, 65535, port.getText().getIntValue());
            if (v != prefs().remotePort) { prefs().remotePort = v; changed(); }
        };
        port.onReturnKey = commitPort;
        port.onFocusLost = commitPort;
        addChildComponent (qr);
        addAndMakeVisible (clients);
        clients.setMultiLine (true);
        clients.setReadOnly (true);
        clients.setFont (theme::mono (12.0f));
        refresh();
        startTimer (1000);
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, remoteH);
        option (r, enabled);
        status.setBounds (r.removeFromTop (22).withWidth (juce::jmin (kMaxWidth + 160, r.getWidth())));
        r.removeFromTop (8);
        auto top = r.removeFromTop (180);
        qr.setBounds (top.removeFromLeft (180));
        top.removeFromLeft (20);
        links.setBounds (top);
        r.removeFromTop (8);
        labelled (r, portL, port, 100);
        section (r, codeH);
        auto line = r.removeFromTop (kLine + 6);
        codeL.setBounds (line.removeFromLeft (kLabelWidth));
        codeText.setBounds (line.removeFromLeft (170));
        newCode.setBounds (line.removeFromLeft (110).reduced (0, 4));
        section (r, spotifyH);
        line = r.removeFromTop (kLine + 6);
        spClientL.setBounds (line.removeFromLeft (kLabelWidth));
        spClient.setBounds (line.removeFromLeft (300).reduced (0, 4));
        line.removeFromLeft (8);
        spLogin.setBounds (line.removeFromLeft (90).reduced (0, 4));
        line.removeFromLeft (8);
        spSite.setBounds (line.removeFromLeft (170).reduced (0, 4));
        spStatus.setBounds (r.removeFromTop (22).withTrimmedLeft (kLabelWidth).withWidth (juce::jmin (kMaxWidth, r.getWidth() - kLabelWidth)));
        section (r, clientsH);
        clients.setBounds (r.withWidth (juce::jmin (kMaxWidth, r.getWidth())));
    }

private:
    Session::AppPrefs& prefs() { return ctx.session->prefs; }

    void changed()
    {
        ctx.session->prefsVersion.fetch_add (1);
        if (ctx.prefsChanged) ctx.prefsChanged();   // the app applies it (and makes a code the first time)
        refresh();
    }

    void timerCallback() override
    {
        UiActivity busy ("settings: remote page refresh");
        if (isShowing()) refresh();
    }

    void refresh()
    {
        auto* rc = RemoteControl::get();
        const bool on = rc != nullptr && rc->getServer().isRunning();
        juce::String s;
        if (! prefs().remoteEnabled) s = prefs().dashLocal && on ? "スマートフォン／タブレット向けはオフです（このPCでのみ開きます。「ツール > ダッシュボード」用）。"
                                                                 : "オフ: ポートは開いていません。";
        else if (! on)               s = "実行されていません: " + (rc != nullptr ? rc->getServer().getLastError() : juce::String());
        else                         s = "オンです。スマートフォンのカメラでコードをスキャンするか、そのブラウザーでこのアドレスを開いてください:";
        status.setText (s, juce::dontSendNotification);
        status.setColour (juce::Label::textColourId, prefs().remoteEnabled && ! on ? theme::mute : theme::text);

        const auto code = prefs().remoteCode;
        codeText.setText (code.isEmpty() ? juce::String ("-") : remote::Server::formatCode (code), juce::dontSendNotification);
        const auto all = on ? rc->links() : juce::StringArray();
        links.setText (on ? (all.isEmpty() ? juce::String ("ネットワーク接続がありません") : all.joinIntoString ("\n")) : juce::String(),
                       juce::dontSendNotification);
        const auto link = on ? rc->preferredLink() : juce::String();
        qr.setVisible (link.isNotEmpty());
        if (link.isNotEmpty()) qr.setText (link + "#k=" + remote::Server::normaliseCode (code));
        for (auto* c : { (juce::Component*) &port, (juce::Component*) &codeText, (juce::Component*) &newCode })
            c->setAlpha (prefs().remoteEnabled ? 1.0f : 0.5f);

        juce::String t;
        if (on)
        {
            const auto list = rc->getServer().getClients();
            if (list.empty()) t = "接続中のスマートフォンやタブレットはありません。";
            for (auto& cl : list)
            {
                const int min = (int) (cl.seconds / 60.0);
                t << cl.device.paddedRight (' ', 18) << "  " << cl.address.paddedRight (' ', 16) << "  "
                  << (min < 1 ? juce::String ("たった今") : juce::String (min) + " 分前") << "\n";
            }
        }
        if (t != clients.getText()) clients.setText (t, false);

        if (rc != nullptr)
        {
            const auto sp = rc->getSpotify().getStatus();
            juce::String st = sp.loggingIn ? "ブラウザーでのログインを待っています..."
                            : sp.loggedIn ? "ログイン済み" + (sp.user.isNotEmpty() ? ": " + sp.user : juce::String()) + "."
                            : sp.clientId.isEmpty() ? "未設定です。" : "ログインしていません。";
            if (sp.error.isNotEmpty() && ! sp.loggingIn) st = sp.error;
            spStatus.setText (st, juce::dontSendNotification);
            spStatus.setColour (juce::Label::textColourId, sp.error.isNotEmpty() && ! sp.loggingIn ? theme::mute : theme::text);
            spLogin.setButtonText (sp.loggedIn ? "ログアウト" : "ログイン");
            spLogin.setEnabled (! sp.loggingIn && (sp.loggedIn || spClient.getText().trim().isNotEmpty()));
        }
    }

    UiContext& ctx;
    Heading remoteH, codeH, clientsH, spotifyH;
    juce::Label spClientL { {}, "クライアントID" }, spStatus;
    juce::TextEditor spClient;
    juce::TextButton spLogin { "ログイン" }, spSite { "developer.spotify.com" };
    juce::ToggleButton enabled;
    juce::Label status, links, codeText, portL { {}, "ポート" }, codeL { {}, "コード" };
    juce::TextButton newCode { "新しいコード" };
    juce::TextEditor port, clients;
    QrView qr;
};

} // namespace

//==============================================================================
//==============================================================================

/** Start with Windows, system tray, updates and installation, shutdown. */
class GeneralTab final : public SettingsPage, private juce::Timer
{
public:
    explicit GeneralTab (UiContext& c) : ctx (c)
    {
        addHeading (startH, "起動", "\"Windowsの起動時に起動\" は、ログオン直後、他のアプリより前に、高い優先度でHydraを開始するため、"
                                       "最初から音声が使えます。\"トレイに隠して起動する\" と組み合わせてください。");
        addHeading (trayH, "システムトレイ", "\"トレイに隠す\" を使うと、閉じるボタンはウィンドウを隠すだけで、ミキサーは実行され続けます。"
                                          "終了するには、下の \"シャットダウン\" またはトレイアイコンの右クリックメニューを使ってください。");

        bindPref (ctx, trayIcon,  &Session::AppPrefs::trayIcon,       "システムトレイ（通知領域）にHydra Mixerを表示する");
        bindPref (ctx, closeTray, &Session::AppPrefs::closeToTray,    "閉じるボタンでトレイに隠す（音声は継続します）");
        bindPref (ctx, minTray,   &Session::AppPrefs::minimiseToTray, "タスクバーではなくトレイに最小化する");
        bindPref (ctx, startTray, &Session::AppPrefs::startInTray,    "トレイに隠して起動する");
        for (auto* b : { &autostart, &trayIcon, &closeTray, &minTray, &startTray }) addAndMakeVisible (b);

        // Updates and installation.
        addHeading (updH, "アップデートとインストール",
                    "Hydraは起動時と6時間ごとにGitHubで新しいバージョンを確認します。新しいバージョンは上部のバーにバッジとして表示され、"
                    "ワンクリックでダウンロード、確認、設定の保存を行い、そのバージョンでHydraを再起動します。\n\n"
                    "ベータ版は新機能を早く使えますが、テストは少なめです。\n\n"
                    "インストールされたコピーはユーザーフォルダー内に置かれるため（管理者権限は不要）、アップデートは確認なしで実行されます。"
                    "ネットワークアクセス（Hydra Link、スマートフォン操作）は、プログラムパスごとにWindowsファイアウォールで一度許可されます。");
        bindPref (ctx, updCheck, &Session::AppPrefs::updateCheck, "アップデートを自動的に確認する");
        bindPref (ctx, updBeta, &Session::AppPrefs::updateBeta, "ベータ版を含める");
        for (auto* c : std::initializer_list<juce::Component*> { &updCheck, &updBeta, &checkNow, &updStatus, &installInfo, &installBtn, &fwInfo, &fwBtn })
            addAndMakeVisible (c);
        styleLabel (updStatus);
        styleLabel (installInfo);
        styleLabel (fwInfo);
        checkNow.onClick = [this] { if (ctx.checkForUpdates) ctx.checkForUpdates(); };
        installBtn.onClick = [this]
        {
            // The installer is this exe with --install (it closes this mixer and starts the installed one).
            if (install::isRunningInstalled()) return;
            install::runningExe().startAsProcess (install::kInstallArgument);
        };
        fwBtn.onClick = [this]
        {
            fwBtn.setEnabled (false);
            juce::Component::SafePointer<GeneralTab> safe (this);
            juce::Thread::launch ([safe]
            {
                install::requestFirewall (install::runningExe(), true);
                juce::MessageManager::callAsync ([safe] { if (safe != nullptr) { safe->fwBtn.setEnabled (true); safe->refreshInstall(); } });
            });
        };
        refreshInstall();
        startTimerHz (2);

        addAndMakeVisible (shutdown);
        shutdown.setColour (juce::TextButton::buttonColourId, theme::mute.withAlpha (0.25f));
        shutdown.onClick = [this] { if (ctx.shutdown) ctx.shutdown(); };

        // Start with Windows (Task Scheduler entry, see Autostart). Asking schtasks.exe can take seconds and froze
        // the window while the settings opened: asked in the background, the box is greyed out until the answer is there.
        autostart.setButtonText ("Windowsの起動時にHydra Mixerを起動する");
        autostart.setTooltip ("ログオン直後、他のアプリより前に、高い優先度で開始するため、"
                              "最初から音声が使えます。\"トレイに隠して起動する\" と組み合わせてください。");
        autostart.setEnabled (false);
        autostart.onClick = [this]
        {
            const bool want = autostart.getToggleState();
            autostart.setEnabled (false);
            runAutostart ([want] { return Autostart::setEnabled (want); });
        };
        runAutostart ({});
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, startH);
        option (r, autostart);
        option (r, startTray);
        section (r, trayH);
        option (r, trayIcon);
        option (r, closeTray);
        option (r, minTray);
        section (r, updH);
        {
            auto line = r.removeFromTop (28);
            updCheck.setBounds (line.removeFromLeft (300));
            updBeta.setBounds (line.removeFromLeft (220));
            r.removeFromTop (4);
            line = r.removeFromTop (30);
            checkNow.setBounds (line.removeFromLeft (150));
            line.removeFromLeft (12);
            updStatus.setBounds (line.withWidth (juce::jmin (kMaxWidth - 162, line.getWidth())));
            r.removeFromTop (8);
            line = r.removeFromTop (30);
            installBtn.setBounds (line.removeFromRight (installBtn.isVisible() ? 150 : 0));
            installInfo.setBounds (line.withWidth (juce::jmin (kMaxWidth - 162, line.getWidth())));
            r.removeFromTop (4);
            line = r.removeFromTop (30);
            fwBtn.setBounds (line.removeFromRight (fwBtn.isVisible() ? 150 : 0));
            fwInfo.setBounds (line.withWidth (juce::jmin (kMaxWidth - 162, line.getWidth())));
        }
        // Shut down at the bottom, set apart from the options.
        auto bottom = getLocalBounds().reduced (24, 18).removeFromBottom (32);
        shutdown.setBounds (bottom.removeFromLeft (220).withY (juce::jmax (bottom.getY(), r.getY() + 20)));
    }

private:
    void timerCallback() override
    {
        if (! isShowing() || ctx.updater == nullptr) return;
        const auto st = ctx.updater->getStatus();
        using S = Updater::State;
        juce::String t;
        switch (st.state)
        {
            case S::idle:        t = "バージョン " + install::currentVersion() + "、まだ確認していません"; break;
            case S::checking:    t = "アップデートを確認しています..."; break;
            case S::upToDate:    t = "バージョン " + install::currentVersion() + " が最新です" + (ctx.session != nullptr && ctx.session->prefs.updateBeta ? "（ベータ版を含む）" : ""); break;
            case S::available:   t = st.release.version + (st.release.prerelease ? "（ベータ版）" : "") + " が利用可能です。上部のバッジをクリックしてください"; break;
            case S::downloading: t = "ダウンロード中: " + st.release.version + ": " + juce::String (juce::roundToInt (st.progress * 100.0f)) + " %"; break;
            case S::ready:       t = st.release.version + " のダウンロードが完了しました"; break;
            case S::failed:      t = "アップデート: " + st.error; break;
        }
        if (st.lastCheck.toMilliseconds() > 0 && st.state != S::checking) t << "  (" << st.lastCheck.formatted ("%H:%M") << ")";
        if (t != updStatus.getText()) updStatus.setText (t, juce::dontSendNotification);
        checkNow.setEnabled (st.state != S::checking && st.state != S::downloading);
    }

    /** Installation state and the firewall rule of this exe (reading the firewall needs no administrator rights). */
    void refreshInstall()
    {
        const bool installed = install::isRunningInstalled();
        installInfo.setText (installed ? "インストール先: " + install::installDir().getFullPathName()
                                       : "未インストール: 実行元は " + install::runningExe().getParentDirectory().getFullPathName(),
                             juce::dontSendNotification);
        installBtn.setVisible (! installed);
        const bool allowed = install::firewallAllows (install::runningExe());
        fwInfo.setText (allowed ? "Windowsファイアウォールでネットワークアクセスが許可されています（すべてのネットワーク）"
                                : "ネットワークアクセス: Hydra Linkまたはリモートを初めてオンにしたときにWindowsが確認します", juce::dontSendNotification);
        fwBtn.setVisible (! allowed);
        resized();
    }

    /** Runs action (may be empty) and then reads the autostart state, both on a background thread. */
    void runAutostart (std::function<juce::String()> action)
    {
        juce::Component::SafePointer<GeneralTab> safe (this);
        juce::Thread::launch ([safe, action]
        {
            const auto error = action != nullptr ? action() : juce::String();
            const bool on = Autostart::isEnabled();
            juce::MessageManager::callAsync ([safe, error, on]
            {
                if (safe == nullptr) return;
                safe->autostart.setToggleState (on, juce::dontSendNotification);
                safe->autostart.setEnabled (true);
                if (error.isNotEmpty())
                    dialog::message (safe.getComponent(), dialog::Kind::warning, "Windowsと一緒に起動", error);
            });
        });
    }

    UiContext& ctx;
    Heading startH, trayH, updH;
    juce::ToggleButton updCheck, updBeta;
    juce::TextButton checkNow { "今すぐ確認" }, installBtn { "インストール..." }, fwBtn { "今すぐ許可" };
    juce::Label updStatus, installInfo, fwInfo;
    juce::ToggleButton autostart, trayIcon, closeTray, minTray, startTray;
    juce::TextButton shutdown { "Hydra Mixerを終了" };
};

//==============================================================================
/** Size of the interface and the text, theme, how the channels are laid out. */
class DisplayTab final : public SettingsPage
{
public:
    explicit DisplayTab (UiContext& c) : ctx (c)
    {
        addHeading (lookH, "サイズとテーマ");
        addHeading (layoutH, "チャンネルレイアウト", "アダプティブストリップ: 余裕がある場合、グループはコンパクトに中央へ配置され、"
                                               "ストリップは少し大きくなります。横向きチャンネル: 1チャンネルにつき1行で、フェーダーは横向きです。"
                                               "仕切り: すべてのチャンネルが収まらない間は、ドラッグしてグループにより多くのスペースを与えられます。");
        for (auto* l : { &uiScaleL, &fontScaleL, &themeL }) { addAndMakeVisible (l); styleLabel (*l); }

        auto& prefs = ctx.session->prefs;
        // Zoom of the main window and text size, both with the same steps.
        auto setupScale = [this] (juce::ComboBox& box, float current, float Session::AppPrefs::* field)
        {
            addAndMakeVisible (box);
            int id = 1, sel = 0, bestDiff = 1000;
            for (int pc : { 75, 80, 90, 100, 110, 125, 150, 175, 200 })
            {
                box.addItem (juce::String (pc) + " %", id);
                if (const int d = std::abs (pc - juce::roundToInt (current * 100.0f)); d < bestDiff) { bestDiff = d; sel = id; }
                ++id;
            }
            box.setSelectedId (sel, juce::dontSendNotification);
            box.onChange = [this, &box, field]
            {
                ctx.session->prefs.*field = box.getText().getFloatValue() / 100.0f;
                ctx.session->prefsVersion.fetch_add (1);
                if (ctx.prefsChanged) ctx.prefsChanged();
            };
        };
        setupScale (uiScale, prefs.uiScale, &Session::AppPrefs::uiScale);
        setupScale (fontScale, prefs.fontScale, &Session::AppPrefs::fontScale);
        uiScale.setTooltip ("メインウィンドウ内のすべての要素のサイズです。ストリップが収まらなくなると横にスクロールします。");
        fontScale.setTooltip ("すべてのウィンドウのテキストサイズ（開いているウィンドウは再構築／再度開いたときに更新されます）");

        addAndMakeVisible (themeBox);
        // Ids = Style + 1 (legacy 1, dark 2, darker 3, light 4); listed in the order people pick them.
        themeBox.addItem ("ダーク", 2);
        themeBox.addItem ("より暗い", 3);
        themeBox.addItem ("ライト", 4);
        themeBox.addItem ("レガシー", 1);
        themeBox.setSelectedId ((int) theme::styleFromName (prefs.theme) + 1, juce::dontSendNotification);
        themeBox.setTooltip ("アプリの見た目です。ダーク: 青みがかったグレー。より暗い: ほぼ黒のグラファイト。ライト: 明るい青みがかったグレー。"
                             "レガシー: 角丸のカードと丸いフェーダーを使った最初の見た目です。");
        themeBox.onChange = [this]
        {
            ctx.session->prefs.theme = theme::styleName ((theme::Style) juce::jlimit (0, 3, themeBox.getSelectedId() - 1));
            ctx.session->prefsVersion.fetch_add (1);
            if (ctx.prefsChanged) ctx.prefsChanged();
        };

        bindPref (ctx, adaptiveStrips, &Session::AppPrefs::adaptiveStrips,   "アダプティブストリップ: コンパクトなグループを中央に配置し、余裕があるときはストリップを大きくする");
        bindPref (ctx, horizontal,     &Session::AppPrefs::horizontalStrips, "横向きチャンネル: 1チャンネルにつき1行、フェーダーは横向き");
        bindPref (ctx, stripDividers,  &Session::AppPrefs::stripDividers,    "チャンネルが収まらないときにドラッグできる仕切り（オフ: 共通のスクロールバー1つ）");
        bindPref (ctx, fitWindow,      &Session::AppPrefs::fitWindow,        "ウィンドウを常に必要な大きさにする: 表示されるたびに収まるサイズになります");
        for (auto* b : { &adaptiveStrips, &horizontal, &stripDividers, &fitWindow }) addAndMakeVisible (b);
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, lookH);
        labelled (r, uiScaleL, uiScale, 140);
        labelled (r, fontScaleL, fontScale, 140);
        labelled (r, themeL, themeBox, 140);
        section (r, layoutH);
        for (auto* b : { &adaptiveStrips, &horizontal, &stripDividers, &fitWindow }) option (r, *b);
    }

private:
    UiContext& ctx;
    Heading lookH, layoutH;
    juce::Label uiScaleL { {}, "インターフェースサイズ" }, fontScaleL { {}, "テキストサイズ" }, themeL { {}, "テーマ" };
    juce::ComboBox uiScale, fontScale, themeBox;
    juce::ToggleButton adaptiveStrips, horizontal, stripDividers, fitWindow;
};

//==============================================================================
/** A tab whose page is built the first time it is shown. Why: building all nine pages up front (device lists, MIDI
 *  ports, VAC queries, plugin list ...) made the first opening of the Settings window slow; now only the page that is
 *  opened is built. Pages that take long to build are reported in hydra.log. */
class LazyTab final : public juce::Component
{
public:
    LazyTab (juce::String n, std::function<juce::Component*()> f) : name (std::move (n)), make (std::move (f)) {}
    void visibilityChanged() override { build(); }
    void resized() override { if (content != nullptr) content->setBounds (getLocalBounds()); }
    void build()
    {
        if (content != nullptr || make == nullptr || ! isVisible()) return;
        UiActivity busy ("settings: building a page");
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        content.reset (make());
        make = nullptr;
        addAndMakeVisible (*content);
        content->setBounds (getLocalBounds());
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        if (ms > 40.0) logLine ("settings: building the page " + name + " took " + juce::String (juce::roundToInt (ms)) + " ms");
    }

private:
    juce::String name;
    std::function<juce::Component*()> make;
    std::unique_ptr<juce::Component> content;
};

namespace
{
//==============================================================================
/** Two segments at the top of a page that holds two sub-pages (Network: Hydra Link | Phone & Tablet). */
class Segments final : public juce::Component
{
public:
    explicit Segments (juce::StringArray l) : labels (std::move (l)) { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
    std::function<void (int)> onChange;
    int selected = 0;

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::panel2);
        g.fillRoundedRectangle (r, 8.0f);
        g.setColour (theme::outline);
        g.drawRoundedRectangle (r.reduced (0.5f), 8.0f, 1.0f);
        const float w = r.getWidth() / (float) juce::jmax (1, labels.size());
        for (int k = 0; k < labels.size(); ++k)
        {
            const auto seg = juce::Rectangle<float> (r.getX() + w * (float) k, r.getY(), w, r.getHeight()).reduced (3.0f);
            const bool on = k == selected;
            if (on || k == hover)
            {
                g.setColour (on ? theme::raised.brighter (theme::light() ? 0.0f : 0.15f) : theme::raised.withAlpha (0.5f));
                g.fillRoundedRectangle (seg, 6.0f);
            }
            g.setColour (on ? theme::text : theme::textDim);
            g.setFont (theme::font (13.0f, on));
            g.drawText (labels[k], seg, juce::Justification::centred, true);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override { setHover (at (e.x)); }
    void mouseExit (const juce::MouseEvent&) override  { setHover (-1); }
    void mouseDown (const juce::MouseEvent& e) override
    {
        const int k = at (e.x);
        if (k < 0 || k == selected) return;
        selected = k;
        repaint();
        if (onChange) onChange (k);
    }

private:
    int at (int x) const { return labels.isEmpty() ? -1 : juce::jlimit (0, labels.size() - 1, x * labels.size() / juce::jmax (1, getWidth())); }
    void setHover (int k) { if (k != hover) { hover = k; repaint(); } }
    juce::StringArray labels;
    int hover = -1;
};

/** Hydra Camera: a phone's camera as webcam for every app (engine/PhoneCamera.h). */
class CameraTab final : public SettingsPage, private juce::Timer
{
public:
    explicit CameraTab (UiContext& c) : ctx (c)
    {
        addHeading (camH, "スマートフォンをWebカメラとして使う（ベータ版）",
                    "Hydra Linkアプリを入れたスマートフォンのカメラが、このコンピューターで \"Hydra Camera\" になります。Teams、Zoom、"
                    "Discord、OBS、ブラウザー、Windowsのカメラアプリで、通常のWebカメラのように使えます。\n\n"
                    "スマートフォンは、アプリが実際にカメラを表示している間（または下のプレビューがオンの間）だけ撮影して送信するため、"
                    "それ以外ではバッテリー、Wi-Fi、CPUを消費しません。映像はHydra Link経由で送られます（H.264、720pで約4 Mbit/s）。"
                    "音声より少し遅れるため、口の動きと声がずれる場合は、マイクを少し遅らせてください"
                    "（ツール > 同期ディレイ）。\n\n"
                    "ベータ版: すべてのアプリとスマートフォンではまだテストされていません。Windows 11が必要です。ドライバーは不要で、Windows自体がカメラを提供します。管理者権限で一度だけセットアップする必要があります"
                    "。");
        addHeading (phoneH, "スマートフォン側", "Hydra Linkアプリ（Audioページ）でCameraタイルをオンにしてください。スマートフォンは好きな向きで持てます。"
                    "Hydraが映像を正しい向きに回転し、アプリが選んだ形式に合わせます。カメラコントロールでは、"
                    "ここからカメラ、ズーム、露出、フォーカス、ホワイトバランス、モードを選べます。");
        addAndMakeVisible (enabled);
        enabled.setButtonText ("アプリに \"Hydra Camera\" を提供する（ベータ版。映像はHydra Linkアプリから）");
        enabled.setToggleState (prefs().cameraEnabled, juce::dontSendNotification);
        enabled.onClick = [this]
        {
            prefs().cameraEnabled = enabled.getToggleState();
            if (prefs().cameraEnabled) prefs().netEnabled = true;   // the picture comes over Hydra Link
            changed();
        };
        addAndMakeVisible (status); styleLabel (status, false); status.setJustificationType (juce::Justification::topLeft);
        addAndMakeVisible (phoneL);
        styleLabel (phoneL);
        addAndMakeVisible (phone);
        phone.onChange = [this]
        {
            const auto v = phone.getSelectedId() <= 1 ? juce::String() : phone.getText();
            if (v != prefs().cameraPhone) { prefs().cameraPhone = v; changed(); }
        };
        addChildComponent (setup);
        setup.onClick = [this] { runSetup (true); };
        addChildComponent (remove);
        remove.setButtonText ("Windowsから削除");
        remove.setTooltip ("すべてのユーザーについてHydra Cameraの登録を解除します（管理者）");
        remove.onClick = [this] { runSetup (false); };
        addAndMakeVisible (preview);
        preview.setButtonText ("プレビュー");
        preview.setTooltip ("ここに映像を表示します（オンの間、スマートフォンが送信します）");
        preview.onClick = [this] { cam::PhoneCamera::get().setPreview (preview.getToggleState()); screen.repaint(); };
        addAndMakeVisible (screen);
        addAndMakeVisible (controls);
        controls.setButtonText ("カメラコントロール...");
        controls.setTooltip ("大きな映像とスマートフォンのカメラ設定: カメラ、ズーム、ライト、露出、ISO、シャッター、フォーカス、ホワイトバランス、シーンモード");
        controls.onClick = [this] { if (ctx.openCamera) ctx.openCamera(); };
        refresh();
    }

    ~CameraTab() override { cam::PhoneCamera::get().setPreview (false); }

    void visibilityChanged() override
    {
        if (isShowing()) { refresh(); startTimerHz (10); }
        else
        {
            stopTimer();
            if (preview.getToggleState()) { preview.setToggleState (false, juce::dontSendNotification); cam::PhoneCamera::get().setPreview (false); }
        }
    }

    void resized() override
    {
        auto r = beginLayout();
        section (r, camH);
        option (r, enabled);
        status.setBounds (r.removeFromTop (58).withWidth (juce::jmin (kMaxWidth, r.getWidth())));
        auto row = r.removeFromTop (30);
        if (setup.isVisible()) setup.setBounds (row.removeFromLeft (270));
        if (remove.isVisible()) remove.setBounds (row.removeFromLeft (170));
        r.removeFromTop (8);
        labelled (r, phoneL, phone, 260);
        section (r, phoneH);
        {
            auto line = r.removeFromTop (28);
            controls.setBounds (line.getX() + juce::jmin (kMaxWidth, line.getWidth()) - 190, line.getY() + 1, 190, 26);
            preview.setBounds (line.withWidth (juce::jmin (kMaxWidth - 200, line.getWidth())));
        }
        r.removeFromTop (6);
        screen.setBounds (r.removeFromTop (juce::jmin (r.getHeight(), 216)).withWidth (juce::jmin (384, r.getWidth())));
    }

private:
    Session::AppPrefs& prefs() { return ctx.session->prefs; }

    void changed()
    {
        ctx.session->prefsVersion.fetch_add (1);
        if (ctx.prefsChanged) ctx.prefsChanged();
        refresh();
    }

    void timerCallback() override
    {
        UiActivity busyMark ("settings: camera page refresh");
        if (++ticks % 5 == 0) refresh();   // the texts twice a second, the preview 10x
        if (preview.getToggleState()) screen.repaint();
    }

    void runSetup (bool install)
    {
        busy = true;
        refresh();
        juce::Component::SafePointer<CameraTab> safe (this);
        std::thread ([safe, install]
        {
            cam::PhoneCamera::requestSetup (install);   // UAC prompt, waits
            juce::MessageManager::callAsync ([safe] { if (safe != nullptr) { safe->busy = false; safe->refresh(); } });
        }).detach();
    }

    void refresh()
    {
        const auto s = cam::PhoneCamera::get().getStatus();
        juce::String t;
        bool bad = false;
        if (! s.supported) { t = "Windows 11が必要です（Windows 10には、ドライバーなしの仮想カメラがありません）。"; bad = true; }
        else if (busy) t = "管理者の確認を待っています...";
        else if (! s.setUp) { t = "まだセットアップされていません。\"セットアップ\" でHydra CameraをWindowsに登録します（管理者、一度だけ）。"; bad = prefs().cameraEnabled; }
        else if (! prefs().cameraEnabled) t = "オフ: アプリにはHydra Cameraが見えません。";
        else if (! prefs().netEnabled) { t = "Hydra Linkがオフです（ネットワーク経由のオーディオ）。映像はそれを通って送られます。"; bad = true; }
        else
        {
            t << (s.cameraOn ? "アプリでHydra Cameraを使えます。" : "Hydra Cameraを開始しています...");
            if (s.error.isNotEmpty()) { t << "\n" << s.error; bad = true; }
            if (s.phones.isEmpty()) t << "\nカメラを提供しているスマートフォンがありません。Hydra LinkアプリでCameraタイルをオンにしてください。";
            else if (! s.inUse) t << "\n" << (s.phone.isNotEmpty() ? s.phone : s.phones[0]) << " の準備ができました。誰も見ていないため、スマートフォンは送信しません。";
            else if (! s.receiving) t << "\nアプリがカメラを表示しています。次のスマートフォンからの映像を待っています: " << s.phone << "...";
            else
            {
                t << "\n" << s.phone << ": " << s.width << " x " << s.height << ", " << juce::String (s.fps, 0) << " fps, "
                  << juce::String (s.kbps / 1000.0, 1) << " Mbit/s";
                if (s.outWidth > 0) t << "  ->  " << s.outWidth << " x " << s.outHeight;
                if (s.lostFrames > 0) t << ", " << (int) s.lostFrames << " フレーム損失";
            }
        }
        status.setText (t, juce::dontSendNotification);
        status.setColour (juce::Label::textColourId, bad ? theme::mute : theme::text);

        const bool showSetup = s.supported && ! s.setUp && ! busy;
        const bool showRemove = s.supported && s.setUp && ! prefs().cameraEnabled && ! busy;
        setup.setButtonText (s.setUpOld ? "Hydra Cameraを更新（管理者）..." : "Hydra Cameraをセットアップ（管理者）...");
        const bool relayout = setup.isVisible() != showSetup || remove.isVisible() != showRemove;
        setup.setVisible (showSetup);
        remove.setVisible (showRemove);

        juce::StringArray items { "接続中の任意のスマートフォン" };
        for (auto& p : s.phones) items.addIfNotAlreadyThere (p);
        if (prefs().cameraPhone.isNotEmpty()) items.addIfNotAlreadyThere (prefs().cameraPhone);
        if (items != phoneItems)
        {
            phoneItems = items;
            phone.clear (juce::dontSendNotification);
            for (int i = 0; i < items.size(); ++i) phone.addItem (items[i], i + 1);
        }
        const int sel = prefs().cameraPhone.isEmpty() ? 1 : items.indexOf (prefs().cameraPhone) + 1;
        if (phone.getSelectedId() != sel) phone.setSelectedId (sel, juce::dontSendNotification);
        for (auto* c : { (juce::Component*) &phone, (juce::Component*) &preview, (juce::Component*) &controls })
            c->setEnabled (prefs().cameraEnabled && s.supported);
        if (relayout) resized();
    }

    /** The newest picture (preview), or a hint. */
    struct Screen final : public juce::Component
    {
        void paint (juce::Graphics& g) override
        {
            auto r = getLocalBounds().toFloat();
            g.setColour (juce::Colours::black);
            g.fillRoundedRectangle (r, 6.0f);
            uint32_t v = 0;
            const auto img = cam::PhoneCamera::get().getPreview (v);
            if (img.isValid())
            {
                juce::Graphics::ScopedSaveState keep (g);
                juce::Path clip;
                clip.addRoundedRectangle (r, 6.0f);
                g.reduceClipRegion (clip);
                g.drawImage (img, r, juce::RectanglePlacement::centred);
            }
            else
            {
                g.setColour (juce::Colours::white.withAlpha (0.45f));
                g.setFont (theme::font (13.0f));
                g.drawText ("映像がありません", getLocalBounds(), juce::Justification::centred);
            }
        }
    };

    UiContext& ctx;
    Heading camH, phoneH;
    juce::ToggleButton enabled, preview;
    juce::Label status, phoneL { {}, "スマートフォン" };
    juce::ComboBox phone;
    juce::TextButton setup, remove, controls;
    juce::StringArray phoneItems;
    Screen screen;
    bool busy = false;
    int ticks = 0;
};

/** Network: audio between computers (Hydra Link), control from phones / tablets (Remote) and the phone's camera. */
class NetworkPage final : public juce::Component
{
public:
    explicit NetworkPage (UiContext& c) : link (c), remote (c), camera (c)
    {
        addAndMakeVisible (segments);
        addChildComponent (link);
        addChildComponent (remote);
        addChildComponent (camera);
        segments.onChange = [this] (int k) { show (k); };
        show (0);
    }
    void show (int k)
    {
        segments.selected = k;
        segments.repaint();
        link.setVisible (k == 0);
        remote.setVisible (k == 1);
        camera.setVisible (k == 2);
    }
    void resized() override
    {
        auto r = getLocalBounds();
        segments.setBounds (r.removeFromTop (40).reduced (24, 4).withWidth (juce::jmin (600, r.getWidth() - 48)));
        link.setBounds (r);
        remote.setBounds (r);
        camera.setBounds (r);
    }

private:
    Segments segments { { "ネットワーク経由のオーディオ", "スマートフォンとタブレット", "スマートフォンカメラ（ベータ版）" } };
    NetworkTab link;
    RemoteTab remote;
    CameraTab camera;
};
} // namespace

//==============================================================================
/** The list of pages at the left, in groups. */
class SettingsPanel::Nav final : public juce::Component
{
public:
    explicit Nav (SettingsPanel& o) : owner (o) {}
    static constexpr int kTitle = 64, kGroup = 26, kItem = 36;

    juce::Rectangle<int> itemArea (int i) const
    {
        int y = kTitle;
        for (int k = 0; k <= i && k < (int) owner.pages.size(); ++k)
        {
            if (k == 0 || owner.pages[(size_t) k].group != owner.pages[(size_t) k - 1].group)
                y += (k == 0 ? 0 : 12) + kGroup;
            if (k == i) return { 10, y, getWidth() - 20, kItem - 4 };
            y += kItem;
        }
        return {};
    }

    void paint (juce::Graphics& g) override
    {
        g.setColour (theme::panel2);
        g.fillRect (getLocalBounds());
        g.setColour (theme::outline);
        g.fillRect (getWidth() - 1, 0, 1, getHeight());
        g.setColour (theme::text);
        g.setFont (theme::font (19.0f, true));
        g.drawText ("設定", juce::Rectangle<int> (22, 18, getWidth() - 30, 30), juce::Justification::centredLeft);
        for (int i = 0; i < (int) owner.pages.size(); ++i)
        {
            const auto& p = owner.pages[(size_t) i];
            const auto r = itemArea (i);
            if (i == 0 || p.group != owner.pages[(size_t) i - 1].group)
            {
                g.setColour (theme::textFaint);
                g.setFont (theme::font (11.0f, true));
                g.drawText (p.group.toUpperCase(), juce::Rectangle<int> (22, r.getY() - kGroup + 4, getWidth() - 30, kGroup - 6),
                            juce::Justification::bottomLeft);
            }
            const bool sel = i == owner.current;
            if (sel || i == hover)
            {
                g.setColour (sel ? theme::raised : theme::raised.withAlpha (0.45f));
                g.fillRoundedRectangle (r.toFloat(), 7.0f);
            }
            if (sel)
            {
                g.setColour (theme::accentIn);
                g.fillRoundedRectangle (juce::Rectangle<float> ((float) r.getX(), (float) r.getY() + 7.0f, 3.0f, (float) r.getHeight() - 14.0f), 1.5f);
            }
            g.setColour (sel ? theme::text : theme::textDim);
            g.setFont (theme::font (14.0f, sel));
            g.drawText (p.name, r.withTrimmedLeft (14), juce::Justification::centredLeft, true);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override { setHover (itemAt (e.getPosition())); }
    void mouseExit (const juce::MouseEvent&) override  { setHover (-1); }
    void mouseDown (const juce::MouseEvent& e) override { if (const int i = itemAt (e.getPosition()); i >= 0) owner.showTab (i); }

private:
    int itemAt (juce::Point<int> p) const
    {
        for (int i = 0; i < (int) owner.pages.size(); ++i)
            if (itemArea (i).contains (p)) return i;
        return -1;
    }
    void setHover (int i)
    {
        if (i == hover) return;
        hover = i;
        setMouseCursor (i >= 0 ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
        repaint();
    }
    SettingsPanel& owner;
    int hover = -1;
};

SettingsPanel::SettingsPanel (UiContext& c) : ctx (c)
{
    auto add = [this] (const char* group, const juce::String& name, const juce::String& subtitle, std::function<juce::Component*()> make)
    {
        Page p;
        p.group = group;
        p.name = name;
        p.subtitle = subtitle;
        p.content = std::make_unique<LazyTab> (name, std::move (make));
        addChildComponent (*p.content);
        pages.push_back (std::move (p));
    };
    // Same order as SettingsPanel::Tab. The audio engine always comes first.
    add ("オーディオ", "オーディオエンジン", "マスターデバイス（ミキサーのクロック）、その他のデバイス、モニタリング",
         [this] { return new AudioTab (ctx, [this] { if (onEngineChanged) onEngineChanged(); }); });
    add ("オーディオ", "仮想ケーブル", "アプリをHydraに取り込み、Hydraの出力をアプリへ送るケーブル",
         [this] { return new CablesTab (ctx, [this] { if (onEngineChanged) onEngineChanged(); }); });
    add ("オーディオ", "プラグイン", "エフェクトチェーン用のVST3プラグイン",
         [this] { return new PluginTab (ctx); });
    add ("接続", "ネットワーク", "コンピューター間のオーディオ（Hydra Link）と、スマートフォンやタブレットからの操作",
         [this] { return new NetworkPage (ctx); });
    add ("接続", "MIDI", "コントローラー、モーターフェーダー、LED",
         [this] { return new MidiTab (ctx); });
    add ("アプリケーション", "一般", "起動、システムトレイ、アップデート",
         [this] { return new GeneralTab (ctx); });
    add ("アプリケーション", "表示", "サイズ、テーマ、チャンネルの配置方法",
         [this] { return new DisplayTab (ctx); });
    add ("アプリケーション", "バックアップと移行", "すべての設定のエクスポートとインポート、自動バックアップ、Voicemeeterインポート",
         [this] { return new BackupTab (ctx, [this] { if (onSessionReplaced) onSessionReplaced(); },
                                         [this] { if (onEngineChanged) onEngineChanged(); }); });
    nav = std::make_unique<Nav> (*this);
    addAndMakeVisible (*nav);
    showTab (audio);
}

SettingsPanel::~SettingsPanel() = default;

void SettingsPanel::showTab (int i)
{
    i = juce::jlimit (0, (int) pages.size() - 1, i);
    if (i == current) return;
    current = i;
    for (int k = 0; k < (int) pages.size(); ++k)
        pages[(size_t) k].content->setVisible (k == i);   // LazyTab builds its page when it becomes visible
    if (nav != nullptr) nav->repaint();
    repaint (headerArea);
}

void SettingsPanel::paint (juce::Graphics& g)
{
    if (paintFrom > 0.0) uiActivity.store ("settings: drawing the window");   // cleared in paintOverChildren
    g.fillAll (theme::bg);
    if (! juce::isPositiveAndBelow (current, (int) pages.size())) return;
    const auto& p = pages[(size_t) current];
    auto h = headerArea.reduced (24, 0);
    g.setColour (theme::text);
    g.setFont (theme::font (21.0f, true));
    g.drawText (p.name, h.removeFromTop (34).withTrimmedTop (8), juce::Justification::bottomLeft, true);
    g.setColour (theme::textDim);
    g.setFont (theme::font (13.0f));
    g.drawText (p.subtitle, h.removeFromTop (22), juce::Justification::centredLeft, true);
    g.setColour (theme::outline.withAlpha (0.6f));
    g.fillRect (headerArea.getX() + 24, headerArea.getBottom() - 1, headerArea.getWidth() - 48, 1);
}

void SettingsPanel::paintOverChildren (juce::Graphics&)
{
    if (paintFrom <= 0.0) return;
    uiActivity.store (nullptr);
    const double ms = juce::Time::getMillisecondCounterHiRes() - paintFrom;
    paintFrom = 0.0;
    if (ms > 100.0) logLine ("settings: shown after " + juce::String (juce::roundToInt (ms)) + " ms (opening + first drawing)");
}

void SettingsPanel::lookAndFeelChanged()
{
    repaint();
}

void SettingsPanel::resized()
{
    auto r = getLocalBounds();
    nav->setBounds (r.removeFromLeft (kNavWidth));
    headerArea = r.removeFromTop (76);
    for (auto& p : pages) p.content->setBounds (r);
}

//==============================================================================
struct MidiMapPanel::Row : juce::Component
{
    Row (MidiMapPanel& o) : owner (o)
    {
        addAndMakeVisible (mode);
        addAndMakeVisible (invert);
        addAndMakeVisible (remove);
        for (int i = 0; i < MidiMapping::kNumModes; ++i)
            mode.addItem (MidiMapping::modeName ((MidiMapping::Mode) i), i + 1);
        mode.setTooltip ("トグル: 押すたびに切り替わります。モーメンタリー: 押している間だけオン。トグル + モーメンタリー: タップで切り替わり、"
                         "長押しして離すと元に戻ります");
        mode.onChange = [this] { owner.ctx.midi.setMappingMode (row, (MidiMapping::Mode) (mode.getSelectedId() - 1)); };
        invert.setButtonText ("反転");
        invert.onClick = [this] { owner.ctx.midi.setMappingInvert (row, invert.getToggleState()); };
        remove.onClick = [this] { auto& o2 = owner; const int r = row; juce::MessageManager::callAsync ([&o2, r] { o2.ctx.midi.removeMapping (r); }); };

        for (auto* l : { &minLabel, &maxLabel })
        {
            addAndMakeVisible (l);
            l->setEditable (true, true, false);
            l->setJustificationType (juce::Justification::centred);
            l->setFont (theme::font (12.5f));
            l->setColour (juce::Label::backgroundColourId, theme::bg);
            l->setColour (juce::Label::outlineColourId, theme::outline);
            l->setTooltip ("MIDIレンジ: 値を入力してください（例: 0や-inf）。ハードウェアコントロールはこの範囲だけを動きます");
        }
        minLabel.onTextChange = [this] { applyRange (minLabel.getText(), true); };
        maxLabel.onTextChange = [this] { applyRange (maxLabel.getText(), false); };
    }

    /** Parses "0", "-6 dB", "-inf", "75 %" ... in the parameter's own unit. */
    void applyRange (const juce::String& text, bool isMin)
    {
        if (param == nullptr) return;
        const auto t = text.trim().toLowerCase();
        float v = t.startsWith ("-inf") ? param->range.start : t.retainCharacters ("-+.,0123456789").replaceCharacter (',', '.').getFloatValue();
        v = juce::jlimit (param->range.start, param->range.end, v);
        const float n = param->range.convertTo0to1 (v);
        auto& midi = owner.ctx.midi;
        const int r = row;
        const float lo = isMin ? n : minN, hi = isMin ? maxN : n;
        juce::MessageManager::callAsync ([&midi, r, lo, hi] { midi.setMappingRange (r, lo, hi); });
    }

    void set (int r, const MidiMapping& m)
    {
        row = r;
        paramName = m.param != nullptr ? m.param->name : m.paramId;
        source = m.describe();
        mode.setSelectedId ((int) m.mode + 1, juce::dontSendNotification);
        invert.setToggleState (m.invert, juce::dontSendNotification);
        param = m.param;
        minN = m.minN;
        maxN = m.maxN;
        const bool ranged = param != nullptr && param->type == ParamType::Continuous && ! m.isSwitch();
        minLabel.setVisible (ranged);
        maxLabel.setVisible (ranged);
        if (ranged)
        {
            const auto txt = m.rangeText();
            minLabel.setText (txt.upToFirstOccurrenceOf ("  ->  ", false, false), juce::dontSendNotification);
            maxLabel.setText (txt.fromFirstOccurrenceOf ("  ->  ", false, false), juce::dontSendNotification);
        }
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        g.setColour ((row & 1) ? theme::panel : theme::panel2);
        g.fillRect (getLocalBounds());
        auto r = getLocalBounds().reduced (10, 0);
        g.setColour (theme::text);
        g.setFont (theme::font (13.0f, true));
        g.drawText (paramName, r.removeFromLeft (220), juce::Justification::centredLeft);
        g.setColour (theme::textDim);
        g.setFont (theme::font (12.5f));
        g.drawText (source, r.removeFromLeft (260), juce::Justification::centredLeft);
        if (minLabel.isVisible())
        {
            g.setColour (theme::textFaint);
            g.drawText ("->", minLabel.getRight(), 0, maxLabel.getX() - minLabel.getRight(), getHeight(), juce::Justification::centred);
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (6, 5);
        remove.setBounds (r.removeFromRight (70));
        r.removeFromRight (8);
        invert.setBounds (r.removeFromRight (80));
        r.removeFromRight (8);
        mode.setBounds (r.removeFromRight (150));
        r.removeFromRight (12);
        maxLabel.setBounds (r.removeFromRight (90).reduced (0, 2));
        r.removeFromRight (24);
        minLabel.setBounds (r.removeFromRight (90).reduced (0, 2));
    }

    MidiMapPanel& owner;
    int row = 0;
    Param* param = nullptr;
    float minN = 0.0f, maxN = 1.0f;
    juce::Label minLabel, maxLabel;
    juce::String paramName, source;
    juce::ComboBox mode;
    juce::ToggleButton invert;
    juce::TextButton remove { "削除" };
};

MidiMapPanel::MidiMapPanel (UiContext& c) : ctx (c)
{
    addAndMakeVisible (list);
    list.setModel (this);
    list.setRowHeight (36);
    list.setColour (juce::ListBox::backgroundColourId, theme::panel);
    addAndMakeVisible (learnButton);
    addAndMakeVisible (clearButton);
    addAndMakeVisible (hint);
    hint.setText ("MIDIマッピング\n任意のコントロールを右クリック -> MIDIラーン / MIDIレンジ、またはラーンモードを使ってください。\n\n"
                  "表のレンジ値をクリックして入力してください（例: 0や-inf）。");
    learnButton.setClickingTogglesState (true);
    learnButton.onClick = [this]
    {
        ctx.learnMode = learnButton.getToggleState();
        if (! ctx.learnMode) ctx.midi.cancelLearn();
        if (ctx.learnModeChanged) ctx.learnModeChanged();
    };
    clearButton.onClick = [this]
    {
        juce::Component::SafePointer<MidiMapPanel> safe (this);
        dialog::confirm (this, dialog::Kind::danger, "すべてのMIDIマッピングを消去しますか?",
                         "すべてのMIDI割り当てが削除されます。キーボードショートカットは残ります。", "すべて削除",
                         [safe] { if (safe != nullptr) safe->ctx.midi.clearAll(); });
    };
    startTimerHz (5);
    reload();
}

void MidiMapPanel::paint (juce::Graphics& g) { g.fillAll (theme::bg); }

void MidiMapPanel::resized()
{
    auto r = getLocalBounds().reduced (12);
    auto top = r.removeFromTop (32);
    learnButton.setBounds (top.removeFromLeft (130));
    top.removeFromLeft (8);
    clearButton.setBounds (top.removeFromLeft (110));
    top.removeFromLeft (12);
    hint.setBounds (top.removeFromLeft (InfoButton::kSize).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
    r.removeFromTop (10);
    list.setBounds (r);
}

juce::Component* MidiMapPanel::refreshComponentForRow (int row, bool, juce::Component* existing)
{
    auto* r = dynamic_cast<Row*> (existing);
    if (! juce::isPositiveAndBelow (row, (int) rows.size()))
    {
        delete existing;
        return nullptr;
    }
    if (r == nullptr) { delete existing; r = new Row (*this); }
    r->set (row, rows[(size_t) row]);
    return r;
}

void MidiMapPanel::timerCallback()
{
    learnButton.setToggleState (ctx.learnMode, juce::dontSendNotification);
    if (ctx.midi.mapVersion.load() != seenVersion) reload();
}

void MidiMapPanel::reload()
{
    seenVersion = ctx.midi.mapVersion.load();
    rows = ctx.midi.getMappings();
    list.updateContent();
    list.repaint();
}
} // namespace hydra
