#include "app_settings.h"
#include "app_paths.h"
#include "languages.h"
#include "log.h"
#include "text_utils.h"
#include "neural_voice.h"
#include "voice_effect.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace {
    int toInt(const std::string& s, int fallback) {
        char* end = nullptr;
        long v = std::strtol(s.c_str(), &end, 10);
        return (end && end != s.c_str()) ? (int)v : fallback;
    }
    double toDouble(const std::string& s, double fallback) {
        char* end = nullptr;
        double v = std::strtod(s.c_str(), &end);
        return (end && end != s.c_str()) ? v : fallback;
    }
    bool toBool(const std::string& s) { return s == "1" || s == "true"; }

    // "a,b,resto con, virgole" -> parti (l'ultima prende tutto il resto).
    std::vector<std::string> splitN(const std::string& s, size_t n) {
        std::vector<std::string> parts;
        size_t pos = 0;
        while (parts.size() + 1 < n) {
            size_t comma = s.find(',', pos);
            if (comma == std::string::npos) break;
            parts.push_back(s.substr(pos, comma - pos));
            pos = comma + 1;
        }
        parts.push_back(s.substr(pos));
        return parts;
    }

    // Una riga sola: a capo e "=" non devono rompere il file.
    std::string oneLine(const std::string& s) {
        std::string out = s;
        for (char& c : out) {
            if (c == '\r' || c == '\n') c = ' ';
        }
        return TextUtils::trim(out);
    }
}

AppSettings AppSettings::load() {
    std::string content;
    bool fromBackup = false;
    // Il file rovinato (vuoto: il PC si è spento mentre si salvava) lascia il posto alla copia di sicurezza.
    AppPaths::readFileOrBackup(AppPaths::settingsPath(), content, &fromBackup);
    if (fromBackup) Log::warn("Impostazioni: settings.cfg vuoto o illeggibile, uso la copia di sicurezza (settings.cfg.bak)");
    // Anche senza file: parse() mette i valori predefiniti che dipendono dal file (tasti del mining).
    AppSettings s = parse(content);
    s.sanitize();
    return s;
}

namespace {
    // "keyboard,107" / "keyboard,9,1" (Shift+Tab) / "joystick2,<id>,<pulsante>,<nome>" -> tasto. false se non si capisce.
    bool parseTrigger(const std::string& v, TalkTrigger& t) {
        if (TextUtils::startsWith(v, "keyboard,")) {
            auto p = splitN(v.substr(9), 2);
            t.type = TalkTrigger::Type::Keyboard;
            t.vk = toInt(p[0], 0);
            t.mods = p.size() > 1 ? (toInt(p[1], 0) & (TalkTrigger::Shift | TalkTrigger::Ctrl | TalkTrigger::Alt)) : 0;
            return t.vk > 0 && t.vk <= 254;
        }
        if (TextUtils::startsWith(v, "joystick2,")) {
            auto p = splitN(v.substr(10), 3);
            if (p.size() < 2) return false;
            t.type = TalkTrigger::Type::Joystick;
            t.joystickId = p[0];
            t.buttonIndex = toInt(p[1], 0);
            if (p.size() > 2) t.joystickName = p[2];
            return true;
        }
        return false;
    }

    TalkTrigger keyTrigger(int vk, int mods = 0) {
        TalkTrigger t;
        t.type = TalkTrigger::Type::Keyboard;
        t.vk = vk;
        t.mods = mods;
        return t;
    }
}

AppSettings AppSettings::parse(const std::string& content) {
    AppSettings s;
    // Mining: tasti predefiniti come in Mining Signature Calculator (Num + legge, Num - a mano),
    // finché il file non dice altro (miningConfigured).
    bool miningConfigured = false;
    bool quickBarConfigured = false; // tasto "nascondi tutto" già scelto (anche vuoto)
    bool wheelConfigured = false;    // tasti della ruota già scelti; prima c'era la barra (Num /): si passa a Shift+Tab
    std::istringstream file(content);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (TextUtils::startsWith(line, "\xEF\xBB\xBF")) line.erase(0, 3);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);

        if (key == "userName") s.userName = v;
        else if (key == "wakeWordEnabled") s.wakeWordEnabled = toBool(v);
        else if (key == "deviceName") { if (!v.empty()) s.deviceNames.push_back(v); }
        else if (key == "micGain") s.micGain = (float)toDouble(v, 1.0);
        else if (key == "vadThreshold") s.vadThreshold = toDouble(v, 0.5);
        else if (key == "endSilenceMs") s.endSilenceMs = toInt(v, 700);
        else if (key == "followUpSeconds") s.followUpSeconds = toInt(v, 6);
        else if (key == "replyStyle") s.replyStyle = v;
        else if (key == "conversationTimeoutMin") s.conversationTimeoutMin = toInt(v, 10);
        else if (key == "speechEnabled") s.speechEnabled = toBool(v);
        else if (key == "voiceEngine") s.voiceEngine = v;
        else if (key == "voiceName") s.voiceName = v;
        else if (key == "voiceEffect") s.voiceEffect = v;
        else if (key == "neuralVoice") s.neuralVoice = v;
        else if (key == "neuralVoiceFile") s.neuralVoiceFile = v;
        else if (key == "outputDeviceName") s.outputDeviceName = v;
        else if (key == "speechRate") s.speechRate = toDouble(v, 1.1);
        else if (key == "llmModelFile") s.llmModelFile = v;
        else if (key == "gpuMemoryLimitMb") s.gpuMemoryLimitMb = toInt(v, -1);
        else if (key == "gameEnabled") s.gameEnabled = toBool(v);
        else if (key == "gameTelemetryEnabled") s.gameTelemetryEnabled = toBool(v);
        else if (key == "overlayEnabled") s.overlayEnabled = toBool(v);
        else if (key == "overlayOpacity") s.overlayOpacity = toInt(v, 230);
        else if (key == "overlaySize") s.overlaySize = toInt(v, 160);
        else if (key == "overlayX") s.overlayX = toInt(v, -1);
        else if (key == "overlayY") s.overlayY = toInt(v, -1);
        else if (key == "windowX") s.windowX = toInt(v, -1);
        else if (key == "windowY") s.windowY = toInt(v, -1);
        else if (key == "windowW") s.windowW = toInt(v, -1);
        else if (key == "windowH") s.windowH = toInt(v, -1);
        else if (key == "windowMaximized") s.windowMaximized = toBool(v);
        else if (key == "autoUpdate") s.autoUpdate = toBool(v);
        // Chat di gioco (stesse chiavi di Voice to Chat)
        else if (key == "chatEnabled") s.chatEnabled = toBool(v);
        else if (key == "sourceLang") s.sourceLanguageIndex = toInt(v, 0);
        else if (key == "targetLang") s.targetLanguageIndex = toInt(v, 1);
        else if (key == "autoSend") s.autoSend = toBool(v);
        else if (key == "gamingTone") s.gamingTone = toBool(v);
        else if (key == "silenceThreshold") s.silenceThreshold = toDouble(v, 0.01);
        else if (key == "chatOpenEnabled") s.chatOpenEnabled = toBool(v);
        else if (key == "chatOpenKeyVk") s.chatOpenKeyVk = toInt(v, 0x0D);
        else if (key == "chatSendKeyVk") s.chatSendKeyVk = toInt(v, 0x0D);
        else if (key == "chatOpenDelayMs") s.chatOpenDelayMs = toInt(v, 180);
        else if (key == "typingDelayMs") s.typingDelayMs = toInt(v, 12);
        else if (key == "unicodeFallback") s.unicodeFallback = toBool(v);
        else if (key == "ocrEnabled") s.ocrEnabled = toBool(v);
        else if (key == "ocrTargetLanguageIndex") s.ocrTargetLanguageIndex = toInt(v, 0);
        else if (key == "chatFilterTag") s.chatFilterTag = v;
        else if (key == "ocrRegionX") s.ocrRegionX = toInt(v, -1);
        else if (key == "ocrRegionY") s.ocrRegionY = toInt(v, -1);
        else if (key == "ocrRegionW") s.ocrRegionW = toInt(v, -1);
        else if (key == "ocrRegionH") s.ocrRegionH = toInt(v, -1);
        else if (key == "ocrRegionAngle") s.ocrRegionAngle = toDouble(v, 0.0);
        else if (key == "ocrOverlayX") s.ocrOverlayX = toInt(v, -1);
        else if (key == "ocrOverlayY") s.ocrOverlayY = toInt(v, -1);
        else if (key == "ocrOverlayOpacity") s.ocrOverlayOpacity = toInt(v, 235);
        else if (key == "ocrMaxMessages") s.ocrMaxMessages = toInt(v, 6);
        else if (key == "voiceToChatImported") s.voiceToChatImported = toBool(v);
        // Mining
        else if (key == "miningConfigured") miningConfigured = toBool(v);
        else if (key == "miningEnabled") s.miningEnabled = toBool(v);
        else if (key == "miningRegionX") s.miningRegionX = toInt(v, -1);
        else if (key == "miningRegionY") s.miningRegionY = toInt(v, -1);
        else if (key == "miningRegionW") s.miningRegionW = toInt(v, -1);
        else if (key == "miningRegionH") s.miningRegionH = toInt(v, -1);
        else if (key == "miningOverlayX") s.miningOverlayX = toInt(v, -1);
        else if (key == "miningOverlayY") s.miningOverlayY = toInt(v, -1);
        else if (key == "miningOverlayOpacity") s.miningOverlayOpacity = toInt(v, 235);
        else if (key == "miningOverlayTextOpacity") s.miningOverlayTextOpacity = toInt(v, 255);
        else if (key == "miningOverlaySeconds") s.miningOverlaySeconds = toInt(v, 20);
        else if (key == "miningOverlayBasic") s.miningOverlayBasic = toBool(v);
        else if (key == "miningShowBorder") s.miningShowBorder = toBool(v);
        else if (key == "miningAuto") s.miningAuto = toBool(v);
        else if (key == "miningIntervalMs") s.miningIntervalMs = toInt(v, 1000);
        else if (key == "miningSaveImages") s.miningSaveImages = toBool(v);
        else if (key == "miningMaxQuantity") s.miningMaxQuantity = toInt(v, 40);
        else if (key == "miningSpeak") s.miningSpeak = toBool(v);
        else if (key == "miningLogCsv") s.miningLogCsv = toBool(v);
        // Avvio, ruota, diario di bordo, raffineria
        else if (key == "greetOnStart") s.greetOnStart = toBool(v);
        else if (key == "closeToTray") s.closeToTray = toBool(v);
        else if (key == "quickBarConfigured") quickBarConfigured = toBool(v);
        else if (key == "wheelConfigured") wheelConfigured = toBool(v);
        else if (key == "quickBarEnabled") s.quickBarEnabled = toBool(v);
        else if (key == "wheelGameOnly") s.wheelGameOnly = toBool(v);
        else if (key == "panelMissionsOpen") s.panelMissionsOpen = toBool(v);
        else if (key == "panelRefineryOpen") s.panelRefineryOpen = toBool(v);
        else if (key == "panelLogOpen") s.panelLogOpen = toBool(v);
        else if (key == "panelMissionsX") s.panelMissionsX = toInt(v, -1);
        else if (key == "panelMissionsY") s.panelMissionsY = toInt(v, -1);
        else if (key == "panelRefineryX") s.panelRefineryX = toInt(v, -1);
        else if (key == "panelRefineryY") s.panelRefineryY = toInt(v, -1);
        else if (key == "panelLogX") s.panelLogX = toInt(v, -1);
        else if (key == "panelLogY") s.panelLogY = toInt(v, -1);
        else if (key == "gameLogEnabled") s.gameLogEnabled = toBool(v);
        else if (key == "gameLogAccepted") s.gameLogAccepted = toBool(v);
        else if (key == "gameLogPath") s.gameLogPath = v;
        else if (key == "gameLogSpeakContracts") s.gameLogSpeakContracts = toBool(v);
        else if (key == "gameLogSpeakHealth") s.gameLogSpeakHealth = toBool(v);
        else if (key == "gameLogSpeakZones") s.gameLogSpeakZones = toBool(v);
        else if (key == "gameLogSpeakParty") s.gameLogSpeakParty = toBool(v);
        else if (key == "refinerySpeak") s.refinerySpeak = toBool(v);
        else if (key == "liteMode") s.liteMode = toBool(v);
        else if (key == "quickBarTrigger" || key == "hideAllTrigger") {
            TalkTrigger t;
            if (!parseTrigger(v, t)) continue;
            (key == "quickBarTrigger" ? s.quickBarTriggers : s.hideAllTriggers).push_back(t);
        }
        else if (key == "miningScanTrigger" || key == "miningManualTrigger" || key == "miningBorderTrigger" || key == "miningToggleTrigger") {
            TalkTrigger t;
            if (!parseTrigger(v, t)) continue;
            if (key == "miningScanTrigger") s.miningScanTriggers.push_back(t);
            else if (key == "miningManualTrigger") s.miningManualTriggers.push_back(t);
            else if (key == "miningBorderTrigger") s.miningBorderTriggers.push_back(t);
            else s.miningToggleTriggers.push_back(t);
        }
        else if (key == "trigger" || key == "chatTrigger") {
            // "joystick," della versione molto vecchia di Voice to Chat non si capisce: si rifà a mano.
            TalkTrigger t;
            if (!parseTrigger(v, t)) continue;
            (key == "trigger" ? s.triggers : s.chatTriggers).push_back(t);
        }
    }
    if (!miningConfigured) {
        s.miningScanTriggers = { keyTrigger(VK_ADD) };
        s.miningManualTriggers = { keyTrigger(VK_SUBTRACT) };
    }
    if (!quickBarConfigured) s.hideAllTriggers = { keyTrigger(VK_MULTIPLY) };
    // La ruota (al posto della barra di prima): Shift+Tab, anche per chi aveva il tasto della barra.
    if (!wheelConfigured) s.quickBarTriggers = { keyTrigger(VK_TAB, TalkTrigger::Shift) };
    return s;
}

void AppSettings::importVoiceToChat(const std::string& voiceToChatContent) {
    const AppSettings v = parse(voiceToChatContent); // stesse chiavi: i suoi "trigger" finiscono in v.triggers
    chatTriggers = v.triggers;
    sourceLanguageIndex = v.sourceLanguageIndex;
    targetLanguageIndex = v.targetLanguageIndex;
    autoSend = v.autoSend;
    gamingTone = v.gamingTone;
    silenceThreshold = v.silenceThreshold;
    chatOpenEnabled = v.chatOpenEnabled;
    chatOpenKeyVk = v.chatOpenKeyVk;
    chatSendKeyVk = v.chatSendKeyVk;
    chatOpenDelayMs = v.chatOpenDelayMs;
    typingDelayMs = v.typingDelayMs;
    unicodeFallback = v.unicodeFallback;
    ocrEnabled = v.ocrEnabled;
    ocrTargetLanguageIndex = v.ocrTargetLanguageIndex;
    chatFilterTag = v.chatFilterTag;
    ocrRegionX = v.ocrRegionX;
    ocrRegionY = v.ocrRegionY;
    ocrRegionW = v.ocrRegionW;
    ocrRegionH = v.ocrRegionH;
    ocrOverlayX = v.ocrOverlayX;
    ocrOverlayY = v.ocrOverlayY;
    ocrOverlayOpacity = v.ocrOverlayOpacity;
    ocrMaxMessages = v.ocrMaxMessages;
    voiceToChatImported = true;
    sanitize();
}

std::string AppSettings::serialize() const {
    std::ostringstream o;
    o << "userName=" << oneLine(userName) << "\n";
    o << "wakeWordEnabled=" << (wakeWordEnabled ? 1 : 0) << "\n";
    for (const auto& d : deviceNames) o << "deviceName=" << oneLine(d) << "\n";
    o << "micGain=" << micGain << "\n";
    o << "vadThreshold=" << vadThreshold << "\n";
    o << "endSilenceMs=" << endSilenceMs << "\n";
    o << "followUpSeconds=" << followUpSeconds << "\n";
    o << "replyStyle=" << oneLine(replyStyle) << "\n";
    o << "conversationTimeoutMin=" << conversationTimeoutMin << "\n";
    o << "speechEnabled=" << (speechEnabled ? 1 : 0) << "\n";
    o << "voiceEngine=" << oneLine(voiceEngine) << "\n";
    o << "voiceName=" << oneLine(voiceName) << "\n";
    o << "voiceEffect=" << oneLine(voiceEffect) << "\n";
    o << "neuralVoice=" << oneLine(neuralVoice) << "\n";
    o << "neuralVoiceFile=" << oneLine(neuralVoiceFile) << "\n";
    o << "outputDeviceName=" << oneLine(outputDeviceName) << "\n";
    o << "speechRate=" << speechRate << "\n";
    o << "llmModelFile=" << oneLine(llmModelFile) << "\n";
    o << "gpuMemoryLimitMb=" << gpuMemoryLimitMb << "\n";
    o << "gameEnabled=" << (gameEnabled ? 1 : 0) << "\n";
    o << "gameTelemetryEnabled=" << (gameTelemetryEnabled ? 1 : 0) << "\n";
    o << "overlayEnabled=" << (overlayEnabled ? 1 : 0) << "\n";
    o << "overlayOpacity=" << overlayOpacity << "\n";
    o << "overlaySize=" << overlaySize << "\n";
    o << "overlayX=" << overlayX << "\n";
    o << "overlayY=" << overlayY << "\n";
    o << "windowX=" << windowX << "\n";
    o << "windowY=" << windowY << "\n";
    o << "windowW=" << windowW << "\n";
    o << "windowH=" << windowH << "\n";
    o << "windowMaximized=" << (windowMaximized ? 1 : 0) << "\n";
    o << "autoUpdate=" << (autoUpdate ? 1 : 0) << "\n";
    auto writeTriggers = [&](const char* key, const std::vector<TalkTrigger>& list) {
        for (const auto& t : list) {
            if (t.type == TalkTrigger::Type::Keyboard) {
                o << key << "=keyboard," << t.vk;
                if (t.mods) o << "," << t.mods;
                o << "\n";
            } else if (!t.joystickId.empty()) {
                o << key << "=joystick2," << t.joystickId << "," << t.buttonIndex << "," << oneLine(t.joystickName) << "\n";
            }
        }
    };
    writeTriggers("trigger", triggers);
    // Chat di gioco
    o << "chatEnabled=" << (chatEnabled ? 1 : 0) << "\n";
    writeTriggers("chatTrigger", chatTriggers);
    o << "sourceLang=" << sourceLanguageIndex << "\n";
    o << "targetLang=" << targetLanguageIndex << "\n";
    o << "autoSend=" << (autoSend ? 1 : 0) << "\n";
    o << "gamingTone=" << (gamingTone ? 1 : 0) << "\n";
    o << "silenceThreshold=" << silenceThreshold << "\n";
    o << "chatOpenEnabled=" << (chatOpenEnabled ? 1 : 0) << "\n";
    o << "chatOpenKeyVk=" << chatOpenKeyVk << "\n";
    o << "chatSendKeyVk=" << chatSendKeyVk << "\n";
    o << "chatOpenDelayMs=" << chatOpenDelayMs << "\n";
    o << "typingDelayMs=" << typingDelayMs << "\n";
    o << "unicodeFallback=" << (unicodeFallback ? 1 : 0) << "\n";
    o << "ocrEnabled=" << (ocrEnabled ? 1 : 0) << "\n";
    o << "ocrTargetLanguageIndex=" << ocrTargetLanguageIndex << "\n";
    o << "chatFilterTag=" << oneLine(chatFilterTag) << "\n";
    o << "ocrRegionX=" << ocrRegionX << "\n";
    o << "ocrRegionY=" << ocrRegionY << "\n";
    o << "ocrRegionW=" << ocrRegionW << "\n";
    o << "ocrRegionH=" << ocrRegionH << "\n";
    o << "ocrRegionAngle=" << ocrRegionAngle << "\n";
    o << "ocrOverlayX=" << ocrOverlayX << "\n";
    o << "ocrOverlayY=" << ocrOverlayY << "\n";
    o << "ocrOverlayOpacity=" << ocrOverlayOpacity << "\n";
    o << "ocrMaxMessages=" << ocrMaxMessages << "\n";
    o << "voiceToChatImported=" << (voiceToChatImported ? 1 : 0) << "\n";
    // Mining
    o << "miningConfigured=1\n";
    o << "miningEnabled=" << (miningEnabled ? 1 : 0) << "\n";
    writeTriggers("miningScanTrigger", miningScanTriggers);
    writeTriggers("miningManualTrigger", miningManualTriggers);
    writeTriggers("miningBorderTrigger", miningBorderTriggers);
    writeTriggers("miningToggleTrigger", miningToggleTriggers);
    o << "miningRegionX=" << miningRegionX << "\n";
    o << "miningRegionY=" << miningRegionY << "\n";
    o << "miningRegionW=" << miningRegionW << "\n";
    o << "miningRegionH=" << miningRegionH << "\n";
    o << "miningOverlayX=" << miningOverlayX << "\n";
    o << "miningOverlayY=" << miningOverlayY << "\n";
    o << "miningOverlayOpacity=" << miningOverlayOpacity << "\n";
    o << "miningOverlayTextOpacity=" << miningOverlayTextOpacity << "\n";
    o << "miningOverlaySeconds=" << miningOverlaySeconds << "\n";
    o << "miningOverlayBasic=" << (miningOverlayBasic ? 1 : 0) << "\n";
    o << "miningShowBorder=" << (miningShowBorder ? 1 : 0) << "\n";
    o << "miningAuto=" << (miningAuto ? 1 : 0) << "\n";
    o << "miningIntervalMs=" << miningIntervalMs << "\n";
    o << "miningSaveImages=" << (miningSaveImages ? 1 : 0) << "\n";
    o << "miningMaxQuantity=" << miningMaxQuantity << "\n";
    o << "miningSpeak=" << (miningSpeak ? 1 : 0) << "\n";
    o << "miningLogCsv=" << (miningLogCsv ? 1 : 0) << "\n";
    // Avvio, ruota, diario di bordo, raffineria
    o << "greetOnStart=" << (greetOnStart ? 1 : 0) << "\n";
    o << "closeToTray=" << (closeToTray ? 1 : 0) << "\n";
    o << "quickBarConfigured=1\n";
    o << "wheelConfigured=1\n";
    o << "quickBarEnabled=" << (quickBarEnabled ? 1 : 0) << "\n";
    o << "wheelGameOnly=" << (wheelGameOnly ? 1 : 0) << "\n";
    writeTriggers("quickBarTrigger", quickBarTriggers);
    writeTriggers("hideAllTrigger", hideAllTriggers);
    o << "panelMissionsOpen=" << (panelMissionsOpen ? 1 : 0) << "\n";
    o << "panelRefineryOpen=" << (panelRefineryOpen ? 1 : 0) << "\n";
    o << "panelLogOpen=" << (panelLogOpen ? 1 : 0) << "\n";
    o << "panelMissionsX=" << panelMissionsX << "\n";
    o << "panelMissionsY=" << panelMissionsY << "\n";
    o << "panelRefineryX=" << panelRefineryX << "\n";
    o << "panelRefineryY=" << panelRefineryY << "\n";
    o << "panelLogX=" << panelLogX << "\n";
    o << "panelLogY=" << panelLogY << "\n";
    o << "gameLogEnabled=" << (gameLogEnabled ? 1 : 0) << "\n";
    o << "gameLogAccepted=" << (gameLogAccepted ? 1 : 0) << "\n";
    o << "gameLogPath=" << oneLine(gameLogPath) << "\n";
    o << "gameLogSpeakContracts=" << (gameLogSpeakContracts ? 1 : 0) << "\n";
    o << "gameLogSpeakHealth=" << (gameLogSpeakHealth ? 1 : 0) << "\n";
    o << "gameLogSpeakZones=" << (gameLogSpeakZones ? 1 : 0) << "\n";
    o << "gameLogSpeakParty=" << (gameLogSpeakParty ? 1 : 0) << "\n";
    o << "refinerySpeak=" << (refinerySpeak ? 1 : 0) << "\n";
    o << "liteMode=" << (liteMode ? 1 : 0) << "\n";
    return o.str();
}

void AppSettings::sanitize() {
    // Numeri non numeri ("nan", "inf" scritti a mano): std::clamp non li correggerebbe.
    auto finite = [](auto& v, auto fallback) {
        if (!std::isfinite(v)) v = fallback;
    };
    finite(micGain, 1.0f);
    finite(vadThreshold, 0.5);
    finite(speechRate, 1.1);
    finite(silenceThreshold, 0.01);
    micGain = std::clamp(micGain, 0.2f, 8.0f);
    vadThreshold = std::clamp(vadThreshold, 0.1, 0.95);
    endSilenceMs = std::clamp(endSilenceMs, 300, 2500);
    followUpSeconds = std::clamp(followUpSeconds, 0, 30);
    if (replyStyle != "intere" && replyStyle != "gioco" && replyStyle != "brevi") replyStyle = "gioco";
    conversationTimeoutMin = std::clamp(conversationTimeoutMin, 1, 240);
    speechRate = std::clamp(speechRate, 0.5, 2.0);
    if (gpuMemoryLimitMb < -1) gpuMemoryLimitMb = -1;
    overlayOpacity = std::clamp(overlayOpacity, 60, 255);
    overlaySize = std::clamp(overlaySize, 80, 480);
    if (voiceName.empty()) voiceName = "Elsa";
    if (voiceEngine != "neurale" && voiceEngine != "windows") voiceEngine = "neurale";
    if (!VoiceEffect::isValid(voiceEffect)) voiceEffect = "nessuno";
    if (!NeuralVoice::isPreset(neuralVoice) && !(neuralVoice == NeuralVoice::kFileVoice && !neuralVoiceFile.empty())) {
        neuralVoice = NeuralVoice::presets().front().id;
    }
    // Chat di gioco (come in Voice to Chat)
    sourceLanguageIndex = clampLanguageIndex(sourceLanguageIndex);
    targetLanguageIndex = clampLanguageIndex(targetLanguageIndex);
    ocrTargetLanguageIndex = clampLanguageIndex(ocrTargetLanguageIndex);
    silenceThreshold = std::clamp(silenceThreshold, 0.0005, 0.2);
    chatOpenDelayMs = std::clamp(chatOpenDelayMs, 0, 2000);
    typingDelayMs = std::clamp(typingDelayMs, 0, 200);
    ocrOverlayOpacity = std::clamp(ocrOverlayOpacity, 60, 255);
    ocrMaxMessages = std::clamp(ocrMaxMessages, 1, 20);
    // Leggermente girata (la curva del casco), a decimi di grado.
    ocrRegionAngle = std::isfinite(ocrRegionAngle) ? std::clamp(std::round(ocrRegionAngle * 10.0) / 10.0, -20.0, 20.0) : 0.0;
    if (ocrRegionW <= 0 || ocrRegionH <= 0) ocrRegionAngle = 0.0;
    if (chatOpenKeyVk <= 0 || chatOpenKeyVk > 254) chatOpenKeyVk = 0x0D;
    if (chatSendKeyVk <= 0 || chatSendKeyVk > 254) chatSendKeyVk = 0x0D;
    // Mining
    miningOverlayOpacity = std::clamp(miningOverlayOpacity, 0, 255);          // sfondo: anche niente
    miningOverlayTextOpacity = std::clamp(miningOverlayTextOpacity, 51, 255); // scritte: almeno il 20%
    miningOverlaySeconds = std::clamp(miningOverlaySeconds, 3, 120);
    miningIntervalMs = std::clamp(miningIntervalMs, 300, 5000);
    miningMaxQuantity = std::clamp(miningMaxQuantity, 5, 200);
    if (miningRegionW <= 0 || miningRegionH <= 0) miningRegionX = miningRegionY = miningRegionW = miningRegionH = -1;
}

bool AppSettings::save() const {
    AppPaths::ensureDirectoriesExist();
    // Prima in un file a parte mandato davvero sul disco, poi al posto di quello vero (il vecchio
    // resta come settings.cfg.bak): se il PC si spegne a metà, le impostazioni di prima restano buone.
    return AppPaths::writeFileSafely(AppPaths::settingsPath(), serialize());
}
