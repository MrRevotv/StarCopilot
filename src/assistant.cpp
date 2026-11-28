#include "assistant.h"
#include "app_paths.h"
#include "gpu.h"
#include "log.h"
#include "model_downloader.h"
#include "ppocr.h"
#include "speech_text.h"
#include "speech_utils.h"
#include "text_utils.h"
#include "vad_segmenter.h"
#include "wake_word.h"

#include <windows.h>
#include <objbase.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

namespace {
    constexpr size_t kMaxEntries = 300;
    constexpr int kWakeWindowMs = 8000;     // dopo "Iris" da sola: tempo per dire la richiesta
    constexpr int kEchoGuardMs = 400;       // dopo che Iris ha smesso di parlare, la sua eco può arrivare ancora
    constexpr int kEchoTailMs = 1500;       // fin qui una frase che comincia si confronta ancora con quello che ha detto
    constexpr int kPttGuardMs = 400;
    constexpr double kMinVoicedSeconds = 0.15;
    // Suggerimento per whisper. Una frase intera, non solo "Iris": con il nome
    // da solo whisper lo considera "già detto" e lo toglie dall'inizio della
    // frase ("Iris, che ore sono?" -> "che ore sono?"). Provato con iris_tests --ascolto.
    constexpr const char* kWhisperHint = "Parlo con Iris, la mia assistente vocale.";
    // In gioco: anche i nomi di Star Citizen ("Seraphim" non diventa "sera a film").
    constexpr const char* kWhisperHintGame =
        "Parlo con Iris, la mia assistente vocale, mentre gioco a Star Citizen: rotta per Crusader, Seraphim, Port Tressler, Everus Harbor, "
        "Area18, Lorville, quantum, carrello, scudi.";

    constexpr long long kWhisperMinBytes = 870LL * 1000 * 1000;
    constexpr long long kVadMinBytes = 880LL * 1000;
    constexpr long long kLlmMinBytes = 4600LL * 1000 * 1000;
    constexpr long long kWhisperGpuBytes = 1300LL << 20;
    constexpr long long kVoiceMinBytes = 1800LL * 1000 * 1000;      // Qwen3-TTS-12Hz-1.7B-Base-Q8_0.gguf: 1.847.874.400 byte
    constexpr long long kVoiceMmprojMinBytes = 440LL * 1000 * 1000; // mmproj: 446.422.912 byte
    constexpr long long kVoiceGpuBytes = 2600LL << 20;

    const wchar_t* kWhisperUrl = L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo-q8_0.bin";
    const wchar_t* kVadUrl = L"https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin";
    const wchar_t* kVoiceUrl = L"https://huggingface.co/ggml-org/Qwen3-TTS-12Hz-1.7B-Base-GGUF/resolve/main/Qwen3-TTS-12Hz-1.7B-Base-Q8_0.gguf";
    const wchar_t* kVoiceMmprojUrl = L"https://huggingface.co/ggml-org/Qwen3-TTS-12Hz-1.7B-Base-GGUF/resolve/main/mmproj-Qwen3-TTS-12Hz-1.7B-Base-Q8_0.gguf";
    const wchar_t* kLlmUrl = L"https://huggingface.co/bartowski/Qwen2.5-7B-Instruct-GGUF/resolve/main/Qwen2.5-7B-Instruct-Q4_K_M.gguf";

    long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::string nowHHMM() {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%02d:%02d", t.wHour, t.wMinute);
        return buf;
    }

    int inferenceThreads() {
        int logical = (int)std::thread::hardware_concurrency();
        return std::clamp(logical / 2, 2, 8);
    }

    bool fileExists(const std::wstring& path) {
        DWORD a = GetFileAttributesW(path.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    long long fileSize(const std::wstring& path) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return -1;
        return (static_cast<long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    }

    std::string gigabytes(long long bytes) {
        if (bytes <= 0) return "";
        char buf[32];
        std::snprintf(buf, sizeof(buf), " (%.1f GB)", bytes / 1073741824.0);
        std::string s = buf;
        std::replace(s.begin(), s.end(), '.', ',');
        return s;
    }

    // I due file della voce neurale ci sono (scaricati per intero).
    bool neuralVoiceFilesPresent() {
        return fileExists(AppPaths::neuralVoiceModelPath()) && fileExists(AppPaths::neuralVoiceMmprojPath());
    }

    bool isNewConversationCommand(const std::string& command) {
        const std::string n = WakeWord::normalize(command);
        return n == "nuova conversazione" || n == "ricominciamo" || n == "ricominciamo da capo" || n == "dimentica tutto" ||
               n == "dimentica la conversazione" || n == "cambiamo argomento";
    }

    // Spazio libero sul disco della cartella di "path" (byte); -1 se non si sa.
    long long freeDiskBytes(const std::wstring& path) {
        const std::wstring dir = path.substr(0, path.find_last_of(L"\\/") + 1);
        ULARGE_INTEGER free{};
        if (dir.empty() || !GetDiskFreeSpaceExW(dir.c_str(), &free, nullptr, nullptr)) return -1;
        return (long long)free.QuadPart;
    }

    // Il risultato di un comando di gioco come lo vede il modello (strumento game_command).
    std::string gameToolResult(const GameController::Result& r) {
        return (r.ok ? "Fatto: " : "Errore: ") + (r.shown.empty() ? r.spoken : r.shown) +
               (r.spoken.empty() || r.spoken == r.shown ? "" : " (" + r.spoken + ")");
    }

    // "Imposta la rotta per..." -> "Imposta la rotta per" (il resto arriva dopo).
    std::string withoutTrailingDots(std::string s) {
        while (true) {
            s = TextUtils::trim(s);
            if (s.size() >= 3 && s.compare(s.size() - 3, 3, "\xE2\x80\xA6") == 0) s.resize(s.size() - 3); // …
            else if (!s.empty() && s.back() == '.') s.pop_back();
            else return s;
        }
    }
}

Assistant::Assistant() {
    m_settings = AppSettings::load();
    // La versione si decide qui, una volta: cambiarla dalle Impostazioni riavvia Iris (vedi WebBridge).
    m_lite = m_settings.liteMode;
    m_status.text = "Avvio...";
    loadMemory();
    // Prima che la finestra legga le impostazioni: la chat di gioco con quelle di Voice to Chat
    // (nella versione Lite la chat non c'è: si importa la prima volta che parte quella completa).
    if (!m_lite) importVoiceToChat();
}

Assistant::~Assistant() {
    shutdown();
    if (m_voiceThread.joinable()) m_voiceThread.join(); // partito proprio mentre si chiudeva
}

void Assistant::setListener(Listener listener) {
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_listener = std::move(listener);
}

void Assistant::notify(Event e) {
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    if (m_listener) m_listener(e);
}

// --- Avvio -----------------------------------------------------------------------

void Assistant::start() {
    if (m_worker.joinable() || m_startup.joinable()) return;
    if (m_lite) {
        startLite();
        return;
    }
    m_game.load();
    AppSettings s = settings();
    // La telemetria del gioco: i tasti "interruttore" (armi, scudi, carrello...) guardano com'è la nave
    // prima di premere. nullopt = non si sa (telemetria spenta, gioco chiuso, a piedi): si preme come sempre.
    m_game.setShipStateProvider([this]() -> std::optional<ScTelemetry::ShipState> {
        if (!settings().gameTelemetryEnabled) return std::nullopt;
        return m_telemetry.current();
    });
    applyTelemetry(s);
    m_audio.setGain(s.micGain);
    m_hotkeys.setTalkTriggers(s.triggers);
    m_hotkeys.setChatTriggers(s.chatEnabled ? s.chatTriggers : std::vector<TalkTrigger>{});
    m_hotkeys.setOnTalkStart([this]() { onTalkStart(); });
    m_hotkeys.setOnTalkStop([this]() { onTalkStop(); });
    m_hotkeys.setOnChatStart([this]() { onChatStart(); });
    m_hotkeys.setOnChatStop([this]() { onChatStop(); });
    // F10: invio automatico dei messaggi in chat sì/no, anche mentre giochi (come in Voice to Chat).
    m_hotkeys.registerToggleKey(VK_F10, [this]() {
        if (!settings().chatEnabled) return;
        bool on = false;
        updateSettings([&](AppSettings& x) {
            x.autoSend = !x.autoSend;
            on = x.autoSend;
        });
        m_chat.setNotice(on ? "Invio automatico in chat ATTIVO (F10)" : "Invio automatico in chat SPENTO: il messaggio resta da inviare (F10)");
        m_tts.chime(on ? TtsEngine::Chime::Confirm : TtsEngine::Chime::Error);
    });

    startMining();
    applyMiningKeys(s);
    m_refinery.load();
    applyGameLog(s);

    m_hotkeys.start();

    // La chat di gioco, con i modelli di Iris.
    GameChat::Host host;
    host.settings = [this]() { return settings(); };
    host.updateSettings = [this](const std::function<void(AppSettings&)>& change) { updateSettings(change); };
    host.notify = [this](GameChat::Event e) {
        switch (e) {
        case GameChat::Event::History: notify(Event::ChatHistory); break;
        case GameChat::Event::Screen: notify(Event::Screen); break;
        case GameChat::Event::Filtered: notify(Event::Filtered); break;
        case GameChat::Event::Status: break; // lo stato lo ricalcola refreshState
        }
    };
    host.micLevel = [this]() { return m_audio.getCurrentLevel(); };
    host.micOpen = [this]() { return m_audio.isOpen(); };
    host.onWritten = [this](const std::string& heard, const std::string& written, bool typed) {
        addEntry(Entry::Kind::Tool, std::string(typed ? "In chat: " : "Per la chat (non scritto, in primo piano c'era Iris): ") + written +
                                        (written != heard ? "   (detto: «" + heard + "»)" : ""));
    };
    m_chat.start(std::move(host));

    startVoice(s, true);

    m_worker = std::thread(&Assistant::workerLoop, this);
    m_speechThread = std::thread(&Assistant::speechLoop, this);
    m_listenThread = std::thread(&Assistant::listenLoop, this);
    m_startupRunning = true;
    m_startup = std::thread(&Assistant::startupThread, this);
}

void Assistant::startMining() {
    // Il mining: letture col tasto (o a voce, nella versione completa), risultato a schermo. Non serve il modello.
    MiningScanner::Host miningHost;
    miningHost.settings = [this]() { return settings(); };
    miningHost.notify = [this](MiningScanner::Event e) { notify(e == MiningScanner::Event::Data ? Event::MiningData : Event::Mining); };
    miningHost.speak = [this](const std::string& text) {
        if (settings().speechEnabled) say(text);
    };
    m_miningLog.load();
    m_mining.setOnReading([this](const MiningScanner::Reading& r) {
        if (!m_miningLog.active()) return;
        MiningLog::Entry e;
        e.epoch = (long long)std::time(nullptr);
        e.value = r.decoded.value;
        e.source = r.source;
        const auto& m = r.decoded.matches;
        if (m.empty()) {
            e.outcome = "sconosciuto";
        } else if (m.size() > 1) {
            e.outcome = "ambiguo";
            for (const auto& x : m) e.alternatives.push_back({ MiningLog::gameName(x.name), x.name, x.kind, x.quantity });
        } else {
            e.outcome = r.decoded.corrected ? "probabile" : "certo";
            e.label = m[0].name;
            e.material = MiningLog::gameName(m[0].name);
            e.kind = m[0].kind;
            e.quantity = m[0].quantity;
            if (const Mining::OreInfo* info = Mining::oreInfo(m[0].name)) e.rarity = TextUtils::toLower(Mining::rarityName(info->rarity));
        }
        if (m_miningLog.add(e)) notify(Event::MiningLog);
    });
    m_mining.start(std::move(miningHost));
}

void Assistant::startVoice(const AppSettings& s, bool neural) {
    m_tts.setVoice(s.voiceName);
    m_tts.setRate(s.speechRate);
    m_tts.setEffect(s.voiceEffect);
    m_tts.setOutputDevice(s.outputDeviceName);
    // Versione Lite: solo la voce di Windows (gli avvisi del mining, del diario e della raffineria) e i
    // suoni di conferma; la voce neurale non si scarica e non si carica mai.
    if (neural) m_tts.setNeuralVoice(&m_neural);
    m_tts.start();
}

// --- Versione Lite ----------------------------------------------------------------

namespace {
    constexpr const char* kLiteReady = "Versione Lite: mining, ruota e diario di bordo pronti.";
}

void Assistant::startLite() {
    const AppSettings s = settings();
    Log::info("Versione Lite: mining (OCR), ruota, diario di bordo e raffineria. Niente ascolto, modelli, voce neurale, "
              "comandi di gioco, chat, telemetria, Axis Visualizer e sfera");
    startMining();
    applyMiningKeys(s);
    m_refinery.load();
    applyGameLog(s);
    m_hotkeys.start(); // solo i tasti del mining e della ruota: niente tasti per parlare né per la chat
    startVoice(s, false);
    m_startupRunning = true;
    m_startup = std::thread(&Assistant::liteStartupThread, this);
}

void Assistant::liteStartupThread() {
    struct Done {
        std::atomic<bool>& flag;
        ~Done() { flag = false; }
    } done{ m_startupRunning };

    setStatus(State::Starting, "Avvio della versione Lite...");
    if (!AppPaths::ensureDirectoriesExist()) {
        setStatus(State::Error, "Impossibile creare la cartella %appdata%\\Iris");
        return;
    }
    // L'OCR del mining (PP-OCR, quello di Citizen Assistant) è l'unica cosa da scaricare: 24 MB, una volta
    // sola. Se non si scarica il mining legge con l'OCR di Windows, come nella versione completa.
    if (!PpOcr::filesPresent() && !m_stopping) {
        setStatus(State::Starting, "Scarico l'OCR del mining (circa 24 MB)...");
        auto lastUpdate = Clock::now() - std::chrono::seconds(1);
        std::string error;
        const bool ok = PpOcr::ensureFiles(
            [&](long long doneBytes, long long total) {
                const auto now = Clock::now();
                if (now - lastUpdate < std::chrono::milliseconds(250) || total <= 0) return;
                lastUpdate = now;
                setStatus(State::Starting, "Scarico l'OCR del mining: " + std::to_string(doneBytes * 100 / total) + "%");
            },
            &m_stopping, error);
        if (ok) {
            std::string loadError;
            if (!PpOcr::load(loadError)) Log::warn("OCR del mining: " + loadError);
        } else if (!m_stopping) {
            Log::warn("OCR del mining non scaricato (" + error + "): resta l'OCR di Windows");
        }
        notify(Event::Mining); // la pagina Mining dice con che cosa legge
    }
    if (m_stopping) return;
    setStatus(State::Idle, kLiteReady);
    Log::info("Iris Lite pronta");
}

void Assistant::retryStart() {
    if (m_lite || m_stopping || m_ready || m_startupRunning) return; // (la versione Lite non ha modelli da riprovare)
    if (m_startup.joinable()) m_startup.join();
    m_startupRunning = true;
    m_startup = std::thread(&Assistant::startupThread, this);
}

void Assistant::startupThread() {
    struct Done {
        std::atomic<bool>& flag;
        ~Done() { flag = false; }
    } done{ m_startupRunning };

    Log::info("Avvio di Iris");
    setStatus(State::Starting, "Avvio...");
    if (!AppPaths::ensureDirectoriesExist()) {
        setStatus(State::Error, "Impossibile creare la cartella %appdata%\\Iris", true);
        return;
    }
    if (!m_whisper.isReady()) {
        if (!ensureModel(kWhisperUrl, AppPaths::whisperModelPath(), false, kWhisperMinBytes, "modello vocale", 1)) return;
        if (m_stopping) return;
        if (!ensureModel(kVadUrl, AppPaths::vadModelPath(), false, kVadMinBytes, "rilevatore di voce", 2)) return;
        if (m_stopping) return;
    }
    if (!m_llm.isReady()) {
        const std::string custom = settings().llmModelFile;
        if (custom.empty()) {
            if (!ensureModel(kLlmUrl, AppPaths::llmModelPath(), true, kLlmMinBytes, "modello di linguaggio", 3)) return;
        } else if (!fileExists(AppPaths::llmModelPath(custom))) {
            setStatus(State::Error, "Il modello «" + custom + "» non c'è in %appdata%\\VoiceToChat\\models. Mettilo lì o torna al modello predefinito.", true);
            return;
        }
        if (m_stopping) return;
    }
    // Finché la voce neurale si carica, le frasi la aspettano (niente frasi con la voce di Windows
    // in mezzo); loadModels lo spegne se poi non c'è.
    m_tts.setUseNeural(settings().wantsNeuralVoice() && Gpu::bestDevice());
    // La voce neurale: se il download non riesce, parla la voce di Windows (Iris parte lo stesso).
    // Con le risposte a voce spente non si scarica e non si carica: se le riaccendi e manca, al prossimo avvio.
    if (settings().wantsNeuralVoice() && !m_neural.isReady() && Gpu::bestDevice()) {
        if (!ensureModel(kVoiceUrl, AppPaths::neuralVoiceModelPath(), true, kVoiceMinBytes, "modello della voce", 4, 5) ||
            !ensureModel(kVoiceMmprojUrl, AppPaths::neuralVoiceMmprojPath(), true, kVoiceMmprojMinBytes, "decodificatore della voce", 5, 5)) {
            Log::warn("Voce neurale non scaricata: uso la voce di Windows");
        }
        if (m_stopping) return;
    }
    if (!loadModels()) {
        m_tts.setUseNeural(m_neural.isReady() && settings().wantsNeuralVoice()); // niente attese per una voce che non arriva
        return;
    }
    if (!m_vad.usesModel()) m_vad.init(AppPaths::toLibraryPath(AppPaths::vadModelPath()), 1);

    AppSettings s = settings();
    openAudio(s.deviceNames);
    m_audio.setStreaming(s.wakeWordEnabled);
    m_ready = true;
    m_chat.setReady(true);
    if (!m_audio.isOpen()) {
        setStatus(State::Error, "Nessun microfono disponibile: collegane uno e sceglilo nelle impostazioni. Puoi comunque scrivermi.");
    }
    refreshState();
    Log::info("Iris pronta");
    // Il modello elabora subito istruzioni e strumenti: la prima domanda non aspetta (nel registro
    // la prima risposta dopo l'avvio, col gioco aperto, arrivava fino a 15 secondi dopo).
    requestWarmUp();
    // Il saluto all'avvio solo se lo vuoi (Impostazioni): di base Iris si accende in silenzio.
    if (s.speechEnabled && s.greetOnStart) {
        say(s.userName.empty() ? "Sistemi online. Sono pronta." : "Ciao " + s.userName + ", sono online e pronta.");
    }

    // L'OCR del mining (PP-OCR, quello di Citizen Assistant): 24 MB, una volta sola, dopo che
    // Iris è già pronta. Se non si scarica il mining legge con l'OCR di Windows, come prima.
    if (!PpOcr::filesPresent() && !m_stopping) {
        std::string error;
        if (PpOcr::ensureFiles(nullptr, &m_stopping, error)) {
            std::string loadError;
            if (!PpOcr::load(loadError)) Log::warn("OCR del mining: " + loadError);
        } else if (!m_stopping) {
            Log::warn("OCR del mining non scaricato (" + error + "): resta l'OCR di Windows");
        }
    }
}

bool Assistant::loadModels() {
    while (true) {
        const AppSettings s = settings();
        const int limitMb = s.gpuMemoryLimitMb;
        if ((m_whisper.isReady() || m_llm.isReady()) && (limitMb != m_loadedGpuLimitMb || s.llmModelFile != m_loadedModelFile)) {
            m_whisper.unload();
            m_llm.unload();
            std::lock_guard<std::mutex> lock(m_neuralMutex);
            m_tts.setUseNeural(false);
            m_neural.unload();
        }
        // La voce neurale arriva o se ne va con un limite di memoria: il cervello si rifà della misura giusta.
        if (m_rebalanceLlm.exchange(false) && m_llm.isReady()) m_llm.unload();
        m_loadedGpuLimitMb = limitMb;
        m_loadedModelFile = s.llmModelFile;

        if (!m_whisper.isReady()) {
            setStatus(State::Starting, "Carico il modello vocale...");
            if (!m_whisper.init(AppPaths::toLibraryPath(AppPaths::whisperModelPath()), AppPaths::toLibraryPath(AppPaths::vadModelPath()),
                                inferenceThreads(), limitMb != 0)) {
                setStatus(State::Error, "Il modello vocale non si carica. Cancella ggml-large-v3-turbo-q8_0.bin da %appdata%\\VoiceToChat\\models e premi Riprova.", true);
                return false;
            }
        }
        if (m_stopping) return false;

        // La voce neurale: solo sulla scheda video, e solo se Iris risponde a voce (vedi applyNeuralVoice).
        applyNeuralVoice(true);
        if (m_stopping) return false;

        if (!m_llm.isReady()) {
            setStatus(State::Starting, "Carico il cervello di Iris...");
            const long long voiceBytes = !m_whisper.onGpu() ? 0 : m_whisper.gpuBytes() > 0 ? m_whisper.gpuBytes() : kWhisperGpuBytes;
            // Solo la voce neurale caricata conta. Con le risposte a voce spente il suo posto va al cervello:
            // tenerlo da parte, con un limite di 4 GB, mandava il cervello tutto sul processore (lentissimo).
            // Se le riaccendi con un limite, il cervello si ricarica più piccolo (vedi applyChanges).
            const long long neuralBytes = !m_neural.isReady() ? 0 : m_neural.gpuBytes() > 0 ? m_neural.gpuBytes() : kVoiceGpuBytes;
            const long long budget = limitMb < 0 ? -1 : std::max(0LL, ((long long)limitMb << 20) - voiceBytes - neuralBytes);
            if (!m_llm.init(AppPaths::toLibraryPath(AppPaths::llmModelPath(s.llmModelFile)), inferenceThreads(), budget)) {
                setStatus(State::Error, "Il modello di linguaggio non si carica. Controlla il file .gguf in %appdata%\\VoiceToChat\\models e premi Riprova.", true);
                return false;
            }
        }
        if (m_stopping) return false;

        updateGpuSummary();

        const AppSettings now = settings();
        if (now.gpuMemoryLimitMb == limitMb && now.llmModelFile == s.llmModelFile && now.voiceEngine == s.voiceEngine) return true;
    }
}

bool Assistant::applyNeuralVoice(bool starting) {
    std::lock_guard<std::mutex> lock(m_neuralMutex);
    // Le impostazioni di adesso: si possono cambiare mentre un'altra parte carica la voce.
    const AppSettings s = settings();
    const bool files = neuralVoiceFilesPresent();
    // Solo sulla scheda video (sul processore sarebbe più lenta del parlato), e solo con le risposte a voce
    // accese: spente, i suoi 3 GB restano liberi per il gioco (il suono di conferma non ne ha bisogno).
    const bool want = s.wantsNeuralVoice() && Gpu::bestDevice() && files;
    bool changed = false;
    if (!want && m_neural.isReady()) {
        m_tts.setUseNeural(false);
        const long long bytes = m_neural.gpuBytes() > 0 ? m_neural.gpuBytes() : kVoiceGpuBytes;
        m_neural.unload();
        Log::info(std::string("Voce neurale scaricata (") + (!s.speechEnabled ? "risposte a voce spente" : "voce di Windows") + "): liberati circa " +
                  std::to_string(bytes >> 20) + " MB della scheda video");
        changed = true;
    } else if (want && !m_neural.isReady()) {
        m_tts.setUseNeural(true); // le frasi aspettano lei: la voce di Windows non parla nel frattempo
        if (starting) setStatus(State::Starting, "Carico la voce neurale...");
        else Log::info("Carico la voce neurale");
        if (m_neural.load(AppPaths::toLibraryPath(AppPaths::neuralVoiceModelPath()), AppPaths::toLibraryPath(AppPaths::neuralVoiceMmprojPath()),
                          inferenceThreads())) {
            // La voce scelta (la prima volta il modello genera la predefinita: qualche secondo)
            // e una frase a vuoto con lei: la prima sulla scheda video è lenta.
            if (starting) setStatus(State::Starting, "Preparo la voce neurale...");
            m_neural.setVoice(s.neuralVoice, s.neuralVoiceFile);
            m_neural.prepare();
        } else {
            Log::warn("Voce neurale non caricata: uso la voce di Windows");
        }
        changed = true;
    } else if (!want && !s.speechEnabled && s.voiceEngine == "neurale" && starting) {
        Log::info("Voce neurale non caricata: le risposte a voce sono spente (si carica quando le riaccendi)");
    } else if (!want && s.wantsNeuralVoice() && Gpu::bestDevice() && !files && !starting) {
        Log::info("La voce neurale non è ancora scaricata: si scarica al prossimo avvio (intanto parla la voce di Windows)");
    }
    m_tts.setUseNeural(m_neural.isReady() && s.wantsNeuralVoice());
    return changed;
}

void Assistant::syncNeuralVoice() {
    if (m_stopping) return;
    m_voiceSyncPending = true;
    if (m_voiceSyncRunning.exchange(true)) return; // quello in corso ricontrolla prima di finire
    if (m_voiceThread.joinable()) m_voiceThread.join(); // è finito (o sta uscendo)
    m_voiceThread = std::thread([this]() {
        // Prima finisce l'avvio (o la ricarica dei modelli): un modello alla volta sulla scheda video. Anche
        // l'avvio guarda le impostazioni di adesso, quindi spesso qui poi non resta niente da fare.
        while (m_startupRunning && !m_stopping) Sleep(100);
        do {
            while (m_voiceSyncPending.exchange(false) && !m_stopping) {
                try {
                    if (applyNeuralVoice(false)) updateGpuSummary();
                } catch (const std::exception& e) {
                    Log::error(std::string("Voce neurale: errore interno (") + e.what() + ")");
                }
            }
            m_voiceSyncRunning = false;
            // Una richiesta arrivata proprio adesso (chi l'ha fatta ha visto questo thread ancora acceso): la si fa qui.
        } while (m_voiceSyncPending && !m_stopping && !m_voiceSyncRunning.exchange(true));
    });
}

void Assistant::updateGpuSummary() {
    std::string summary;
    if (!Gpu::bestDevice()) {
        summary = "Nessuna scheda video compatibile: tutto sul processore.";
    } else {
        const std::string voice = m_whisper.onGpu() ? "modello vocale" + gigabytes(m_whisper.gpuBytes()) : "";
        const int layers = m_llm.gpuLayers(), total = m_llm.totalLayers();
        const std::string brain = layers <= 0 ? ""
                                  : layers >= total ? "cervello intero" + gigabytes(m_llm.gpuBytes())
                                                    : "cervello, " + std::to_string(layers) + " parti su " + std::to_string(total) + gigabytes(m_llm.gpuBytes());
        const std::string speech = m_neural.isReady() ? "voce neurale" + gigabytes(m_neural.gpuBytes()) : "";
        std::vector<std::string> parts;
        for (const std::string& p : { voice, speech, brain }) {
            if (!p.empty()) parts.push_back(p);
        }
        if (parts.empty()) summary = "Niente sulla scheda video, tutto sul processore.";
        else {
            summary = "Sulla scheda video: ";
            for (size_t i = 0; i < parts.size(); ++i) summary += (i == 0 ? "" : i + 1 == parts.size() ? " e " : ", ") + parts[i];
            summary += std::string(".") + (layers < total ? " Il resto del cervello sul processore." : "");
        }
    }
    summary += " Modello: " + m_llm.modelName() + ".";
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_gpuSummary = summary;
    }
    Log::info("Memoria video: " + summary);
    notify(Event::Status);
}

void Assistant::reloadModels() {
    if (m_stopping || m_startupRunning || !m_ready) return;
    if (m_startup.joinable()) m_startup.join();
    m_ready = false;
    m_chat.setReady(false);
    m_cancel = true;
    m_tts.stop();
    m_startupRunning = true;
    m_startup = std::thread([this]() {
        struct Done {
            std::atomic<bool>& flag;
            ~Done() { flag = false; }
        } done{ m_startupRunning };
        Log::info("Ricarico i modelli");
        if (!loadModels()) {
            m_tts.setUseNeural(false); // le frasi non devono aspettare una voce neurale che non c'è
            return;
        }
        m_ready = true;
        m_chat.setReady(true);
        refreshState();
        requestWarmUp();
    });
}

std::string Assistant::gpuSummary() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_gpuSummary;
}

bool Assistant::ensureModel(const std::wstring& url, const std::wstring& path, bool gguf, long long minBytes, const char* label, int index,
                            int total) {
    const auto kind = gguf ? ModelDownloader::Kind::Gguf : ModelDownloader::Kind::Whisper;
    if (fileExists(path)) {
        const bool valid = ModelDownloader::looksValid(path, kind);
        const long long size = fileSize(path);
        if (valid && size >= minBytes) return true;
        if (valid) {
            Log::warn("Modello incompleto (" + std::to_string(size) + " byte): riprendo il download");
            MoveFileExW(path.c_str(), (path + L".part").c_str(), MOVEFILE_REPLACE_EXISTING);
        } else {
            Log::warn("Modello non valido, lo riscarico: " + TextUtils::wideToUtf8(path));
            DeleteFileW(path.c_str());
        }
    }
    const std::string what = std::string(label) + " (" + std::to_string(index) + " di " + std::to_string(total) + ")";
    // Prima di cominciare: c'è posto? (Con il disco pieno il download si fermava a metà con
    // "controlla la connessione", che non c'entrava.)
    const long long already = std::max(0LL, fileSize(path + L".part"));
    const long long freeBytes = freeDiskBytes(path);
    if (freeBytes >= 0 && freeBytes < minBytes - already + (200LL << 20)) {
        setStatus(State::Error, "Non c'è abbastanza spazio sul disco per il " + std::string(label) + ": servono circa" +
                                    gigabytes(minBytes - already + (200LL << 20)) + " liberi in %appdata%\\VoiceToChat\\models (ora" +
                                    gigabytes(freeBytes) + "). Libera spazio e premi Riprova.", true);
        return false;
    }
    setStatus(State::Starting, "Scarico il " + what + "...");
    Log::info("Download: " + TextUtils::wideToUtf8(url));
    auto lastUpdate = Clock::now() - std::chrono::seconds(1);
    std::string error;
    bool ok = ModelDownloader::downloadFile(url, path,
        [&](long long done, long long total) {
            auto now = Clock::now();
            if (now - lastUpdate < std::chrono::milliseconds(250)) return;
            lastUpdate = now;
            std::string text = "Scarico il " + what + ": ";
            if (total > 0) text += std::to_string(done * 100 / total) + "% (" + std::to_string(done / 1000000) + " di " + std::to_string(total / 1000000) + " MB)";
            else text += std::to_string(done / 1000000) + " MB";
            setStatus(State::Starting, text);
        },
        &m_stopping, error);
    if (!ok) {
        if (m_stopping) return false;
        if (error.find("disco") != std::string::npos) {
            setStatus(State::Error, "Download del " + std::string(label) + " interrotto: il disco è pieno (o la cartella è protetta). "
                                    "Libera spazio e premi Riprova: riparte da dove si era fermato.", true);
        } else {
            setStatus(State::Error, "Download del " + std::string(label) + " non riuscito (" + error +
                      "). Controlla la connessione e premi Riprova: riparte da dove si era fermato.", true);
        }
        return false;
    }
    if (!ModelDownloader::looksValid(path, kind)) {
        DeleteFileW(path.c_str());
        setStatus(State::Error, "Il file scaricato non è un modello valido. Premi Riprova.", true);
        return false;
    }
    return true;
}

void Assistant::openAudio(const std::vector<std::string>& deviceNames) {
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_pttActive = false;
    m_audio.open(deviceNames);
    m_audio.setGain(settings().micGain);
}

void Assistant::shutdown() {
    if (m_stopping.exchange(true)) return;
    Log::info("Chiusura");
    m_cancel = true;
    m_hotkeys.stop();
    m_telemetry.stop();
    m_gameLog.stop();
    m_mining.shutdown();
    m_chat.shutdown();
    m_tts.stop();
    { std::lock_guard<std::mutex> lock(m_jobMutex); }
    m_jobCv.notify_all();
    { std::lock_guard<std::mutex> lock(m_speechMutex); }
    m_speechCv.notify_all();
    if (m_startup.joinable()) m_startup.join();
    if (m_listenThread.joinable()) m_listenThread.join();
    if (m_speechThread.joinable()) m_speechThread.join();
    if (m_worker.joinable()) m_worker.join();
    if (m_voiceThread.joinable()) m_voiceThread.join();
    m_tts.shutdown();
    std::lock_guard<std::mutex> lock(m_audioMutex);
    m_audio.close();
}

// --- Stato condiviso con la finestra --------------------------------------------

Assistant::Status Assistant::status() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

std::vector<Assistant::Entry> Assistant::conversation() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::vector<Entry>(m_entries.begin(), m_entries.end());
}

std::string Assistant::lastHeard() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastHeard;
}

AppSettings Assistant::settings() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings;
}

std::vector<std::string> Assistant::memory() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_memory;
}

void Assistant::updateSettings(const std::function<void(AppSettings&)>& change) {
    AppSettings before, after;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        before = m_settings;
        change(m_settings);
        m_settings.sanitize();
        after = m_settings;
    }
    if (!after.save()) Log::warn("Impostazioni non salvate (disco pieno o cartella protetta?)");
    applyChanges(before, after);
    notify(Event::Settings);
}

void Assistant::applyChanges(const AppSettings& before, const AppSettings& after) {
    // Mining, ruota e diario di bordo: in tutte e due le versioni.
    const bool miningKeys = !(before.miningScanTriggers == after.miningScanTriggers) || !(before.miningManualTriggers == after.miningManualTriggers) ||
                            !(before.miningBorderTriggers == after.miningBorderTriggers) ||
                            !(before.miningToggleTriggers == after.miningToggleTriggers) || before.miningEnabled != after.miningEnabled;
    const bool barKeys = !(before.quickBarTriggers == after.quickBarTriggers) || !(before.hideAllTriggers == after.hideAllTriggers) ||
                         before.quickBarEnabled != after.quickBarEnabled;
    if (miningKeys || barKeys) applyMiningKeys(after);
    if (before.gameLogEnabled != after.gameLogEnabled || before.gameLogAccepted != after.gameLogAccepted || before.gameLogPath != after.gameLogPath) {
        applyGameLog(after);
    }
    const bool miningLoop = before.miningEnabled != after.miningEnabled || before.miningAuto != after.miningAuto ||
                            before.miningIntervalMs != after.miningIntervalMs || before.miningRegionX != after.miningRegionX ||
                            before.miningRegionY != after.miningRegionY || before.miningRegionW != after.miningRegionW ||
                            before.miningRegionH != after.miningRegionH;
    if (miningLoop) m_mining.settingsChanged();
    if (before.miningEnabled && !after.miningEnabled) m_mining.cancelManualInput();
    // La voce di Windows (nella versione Lite solo per gli avvisi).
    if (before.voiceName != after.voiceName) m_tts.setVoice(after.voiceName);
    if (before.speechRate != after.speechRate) m_tts.setRate(after.speechRate);
    if (before.voiceEffect != after.voiceEffect) m_tts.setEffect(after.voiceEffect);
    if (before.outputDeviceName != after.outputDeviceName) m_tts.setOutputDevice(after.outputDeviceName);
    if (m_lite) {
        // Niente ascolto, modelli, voce neurale, chat di gioco né telemetria da rimettere a posto.
        if (before.speechEnabled && !after.speechEnabled) m_tts.stop();
        return;
    }

    if (!(before.triggers == after.triggers)) m_hotkeys.setTalkTriggers(after.triggers);
    if (!(before.chatTriggers == after.chatTriggers) || before.chatEnabled != after.chatEnabled) {
        m_hotkeys.setChatTriggers(after.chatEnabled ? after.chatTriggers : std::vector<TalkTrigger>{});
    }
    const bool screenChanged = before.ocrEnabled != after.ocrEnabled || before.ocrRegionX != after.ocrRegionX ||
                               before.ocrRegionY != after.ocrRegionY || before.ocrRegionW != after.ocrRegionW ||
                               before.ocrRegionH != after.ocrRegionH || before.ocrRegionAngle != after.ocrRegionAngle ||
                               before.ocrTargetLanguageIndex != after.ocrTargetLanguageIndex ||
                               before.ocrMaxMessages != after.ocrMaxMessages || before.chatFilterTag != after.chatFilterTag;
    if (screenChanged) m_chat.screenSettingsChanged(after.ocrEnabled);
    if (before.micGain != after.micGain) m_audio.setGain(after.micGain);
    if (before.wakeWordEnabled != after.wakeWordEnabled) m_audio.setStreaming(after.wakeWordEnabled);
    if (before.gpuMemoryLimitMb != after.gpuMemoryLimitMb || before.llmModelFile != after.llmModelFile) reloadModels();
    if (before.neuralVoice != after.neuralVoice || before.neuralVoiceFile != after.neuralVoiceFile) {
        m_neural.setVoice(after.neuralVoice, after.neuralVoiceFile); // si prepara alla prossima frase
    }
    if (before.voiceEngine != after.voiceEngine || before.speechEnabled != after.speechEnabled) {
        // Verso Windows o risposte a voce spente: la voce neurale si scarica (memoria della scheda video libera).
        // Verso la voce neurale o riaccese: la si carica (qualche secondo; se manca, la si scarica al prossimo
        // avvio). Whisper e il modello di linguaggio restano dove sono, Iris non si ferma. Il "si aspetta la
        // neurale" va deciso subito: una frase detta adesso la aspetta invece di uscire con la voce di Windows.
        m_tts.setUseNeural(after.wantsNeuralVoice() && Gpu::bestDevice() && neuralVoiceFilesPresent());
        if (after.gpuMemoryLimitMb > 0 && m_ready && !m_startupRunning) {
            // Con un limite di memoria video il cervello va rifatto della misura giusta: più grande senza la
            // voce neurale, più piccolo con lei. Qualche secondo di pausa, solo a questo cambio.
            m_rebalanceLlm = true;
            reloadModels();
        } else {
            syncNeuralVoice();
        }
    }
    if (before.gameTelemetryEnabled != after.gameTelemetryEnabled) applyTelemetry(after);
    if (before.deviceNames != after.deviceNames && m_ready) {
        openAudio(after.deviceNames);
        m_audio.setStreaming(after.wakeWordEnabled);
    }
    if (before.speechEnabled && !after.speechEnabled) m_tts.stop();
}

void Assistant::setStatus(State state, const std::string& text, bool canRetry) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_status.state == state && m_status.text == text && m_status.canRetry == canRetry) return;
        m_status.state = state;
        m_status.text = text;
        m_status.canRetry = canRetry;
    }
    if (state == State::Error) Log::error(text);
    notify(Event::Status);
}

void Assistant::refreshState() {
    if (!m_ready) return;
    const long long now = nowMs();
    const bool speaking = m_tts.isSpeaking();
    if (m_wasSpeaking && !speaking) m_ttsEndedMs = now;
    m_wasSpeaking = speaking;

    std::string busyText, speakingText;
    AppSettings s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        busyText = m_busyText;
        speakingText = m_speakingText;
        s = m_settings;
    }
    if (!m_audio.isOpen() && s.wakeWordEnabled) {
        setStatus(State::Error, "Nessun microfono disponibile: collegane uno e sceglilo nelle impostazioni. Puoi comunque scrivermi.");
        return;
    }
    bool chatOnlyKey = false;
    if (m_pttActive) {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        chatOnlyKey = m_pttUsedChat && !m_pttUsedIris;
    }
    const GameChat::Notice chatNotice = m_chat.notice();
    const bool recentNotice = !chatNotice.text.empty() && GetTickCount64() - chatNotice.tick < 5000;
    if (speaking) setStatus(State::Speaking, speakingText);
    else if (m_pttActive && chatOnlyKey) setStatus(State::Listening, "Detti per la chat: rilascia il tasto quando hai finito");
    else if (m_chat.busy()) {
        const std::string t = m_chat.busyText();
        setStatus(State::Thinking, "Chat: " + (t.empty() ? std::string("in coda...") : t));
    } else if (m_busy || m_pendingForIris > 0) setStatus(State::Thinking, busyText.empty() ? "Ci penso..." : busyText);
    else if (m_pttActive) setStatus(State::Listening, "Ti ascolto: rilascia il tasto quando hai finito");
    else if (recentNotice) setStatus(chatNotice.error ? State::Error : State::Idle, chatNotice.text);
    else if (now < m_awakeUntilMs) setStatus(State::Listening, "Ti ascolto...");
    else if (s.wakeWordEnabled) setStatus(State::Idle, "Dì «Iris» per chiamarmi");
    else if (!s.triggers.empty()) setStatus(State::Idle, "Tieni premuto " + HotkeyListener::describeTrigger(s.triggers.front()) + " per parlarmi");
    else setStatus(State::Idle, "Scrivimi qui sotto, o accendi l'ascolto di «Iris» nelle impostazioni");
}

size_t Assistant::addEntry(Entry::Kind kind, const std::string& text, bool pending) {
    size_t id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_entries.push_back({ kind, nowHHMM(), text, pending });
        while (m_entries.size() > kMaxEntries) {
            m_entries.pop_front();
            m_firstEntryId++;
        }
        id = m_firstEntryId + m_entries.size() - 1;
    }
    notify(Event::Conversation);
    return id;
}

void Assistant::updateEntry(size_t id, const std::string& text, bool pending) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (id < m_firstEntryId || id - m_firstEntryId >= m_entries.size()) return;
        Entry& e = m_entries[id - m_firstEntryId];
        if (e.text == text && e.pending == pending) return;
        e.text = text;
        e.pending = pending;
    }
    notify(Event::Conversation);
}

void Assistant::setLastHeard(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastHeard = text;
    }
    notify(Event::Heard);
}

// --- Ascolto -----------------------------------------------------------------------

void Assistant::listenLoop() {
    VadSegmenter segmenter;
    std::vector<float> buffer, probs;
    bool startedAwake = false, startedWhileSpeaking = false, startedAfterSpeaking = false;
    bool streaming = false;

    int tick = 0;
    while (!m_stopping) {
        Sleep(30);
        // Un errore qui non deve fermare l'ascolto per sempre: si registra e si riparte.
        try {
        refreshState();
        if (++tick % 66 == 0 && m_ready) checkDevices(); // ogni 2 secondi
        const AppSettings s = settings();
        if (!m_ready || !s.wakeWordEnabled) {
            if (streaming) {
                buffer.clear();
                segmenter.reset();
                m_userSpeaking = false;
                streaming = false;
            }
            if (s.wakeWordEnabled) m_audio.takeStream(); // durante il caricamento: si butta
            continue;
        }
        streaming = true;

        VadParams p = segmenter.params();
        p.startThreshold = (float)s.vadThreshold;
        p.endThreshold = std::max(0.15f, (float)s.vadThreshold - 0.15f);
        p.endSilenceMs = s.endSilenceMs;
        if (p.startThreshold != segmenter.params().startThreshold || p.endSilenceMs != segmenter.params().endSilenceMs) segmenter.setParams(p);

        std::vector<float> chunk = m_audio.takeStream();
        buffer.insert(buffer.end(), chunk.begin(), chunk.end());
        const int frames = (int)(buffer.size() / VoiceDetector::kFrameSamples);
        if (frames == 0) continue;
        m_vad.process(buffer.data(), frames * VoiceDetector::kFrameSamples, probs);

        for (int f = 0; f < frames && f < (int)probs.size(); ++f) {
            const long long now = nowMs();
            // Col tasto premuto la frase la prende il tasto: niente doppioni.
            if (m_pttActive || now - m_pttEndedMs < kPttGuardMs) {
                if (segmenter.inSpeech()) {
                    segmenter.reset();
                    m_vad.reset();
                }
                continue;
            }
            const bool was = segmenter.inSpeech();
            const bool done = segmenter.push(buffer.data() + (size_t)f * VoiceDetector::kFrameSamples, probs[f]);
            if (!was && segmenter.inSpeech()) {
                startedAwake = now < m_awakeUntilMs;
                startedWhileSpeaking = m_tts.isSpeaking() || now - m_ttsEndedMs < kEchoGuardMs;
                startedAfterSpeaking = !startedWhileSpeaking && now - m_ttsEndedMs < kEchoTailMs;
                // Mentre parli il modello si prepara (se la frase è per Iris, la risposta parte prima).
                if (!startedWhileSpeaking) requestWarmUp();
            }
            if (was && !segmenter.inSpeech() && !done) Log::info("Ascolto: rumore troppo breve, scartato");
            if (done) {
                Utterance u;
                u.samples = segmenter.takeUtterance();
                char info[160];
                std::snprintf(info, sizeof(info), "Ascolto: frase di %.1f s (rumore di fondo %.4f)%s%s", u.samples.size() / 16000.0,
                              segmenter.noiseFloor(), startedAwake ? ", finestra aperta" : "", startedWhileSpeaking ? ", mentre parlavo" : "");
                Log::info(info);
                u.startedAwake = startedAwake;
                u.startedWhileSpeaking = startedWhileSpeaking;
                u.startedAfterSpeaking = startedAfterSpeaking;
                if (u.startedAwake && !u.startedWhileSpeaking) m_pendingForIris++;
                m_vad.reset();
                {
                    std::lock_guard<std::mutex> lock(m_speechMutex);
                    m_utterances.push_back(std::move(u));
                }
                m_speechCv.notify_one();
            }
        }
        m_userSpeaking = segmenter.inSpeech();
        m_voiceProbability = segmenter.lastProbability();
        m_noiseFloor = segmenter.noiseFloor();
        buffer.erase(buffer.begin(), buffer.begin() + (size_t)frames * VoiceDetector::kFrameSamples);
        } catch (const std::exception& e) {
            Log::error(std::string("Ascolto: errore interno, riparto (") + e.what() + ")");
            buffer.clear();
            segmenter.reset();
            m_userSpeaking = false;
            Sleep(500);
        }
    }
}

void Assistant::checkDevices() {
    const AppSettings s = settings();

    // Uscita: se si usa la predefinita di Windows e cambia (cuffie accese, casse...), la si segue.
    const std::string defaultOut = TtsEngine::defaultOutputName();
    if (s.outputDeviceName.empty() && !m_lastDefaultOutput.empty() && defaultOut != m_lastDefaultOutput && !defaultOut.empty()) {
        Log::info("Uscita predefinita cambiata: " + defaultOut);
        m_tts.reopenOutput();
    }
    m_lastDefaultOutput = defaultOut;

    // Microfono.
    const std::string defaultIn = AudioCapture::defaultCaptureName();
    bool reopen = false;
    std::string why;
    if (s.deviceNames.empty()) {
        if (!m_lastDefaultCapture.empty() && defaultIn != m_lastDefaultCapture && !defaultIn.empty()) {
            reopen = true;
            why = "microfono predefinito cambiato: " + defaultIn;
        }
    } else {
        // Quello scelto c'è? (scollegato, o ricollegato dopo)
        bool present = false;
        for (const auto& d : AudioCapture::listCaptureDevices()) {
            if (d.name == s.deviceNames.front()) present = true;
        }
        if (!present && !m_deviceMissing) Log::warn("Il microfono scelto non c'è più: " + s.deviceNames.front());
        if (present && m_deviceMissing) {
            reopen = true;
            why = "microfono ricollegato: " + s.deviceNames.front();
        }
        m_deviceMissing = !present;
    }
    m_lastDefaultCapture = defaultIn;
    // Aperto ma muto da 3 secondi: il driver si è perso il microfono.
    if (!reopen && m_audio.isOpen() && m_audio.msSinceLastData() > 3000) {
        reopen = true;
        why = "dal microfono non arriva più audio";
    }
    if (!reopen && !m_audio.isOpen() && (!s.deviceNames.empty() ? !m_deviceMissing : !defaultIn.empty())) {
        reopen = true;
        why = "microfono di nuovo disponibile";
    }
    if (reopen) {
        Log::info("Riapro il microfono (" + why + ")");
        openAudio(s.deviceNames);
        m_audio.setStreaming(s.wakeWordEnabled);
    }
}

void Assistant::onTalkStart() { pttDown(false); }
void Assistant::onTalkStop() { pttUp(false); }
void Assistant::onChatStart() { pttDown(true); }
void Assistant::onChatStop() { pttUp(true); }

void Assistant::pttDown(bool forChat) {
    if (!m_ready || m_stopping) return;
    std::lock_guard<std::mutex> lock(m_audioMutex);
    if (!m_pttActive) m_pttUsedIris = m_pttUsedChat = false; // registrazione nuova
    (forChat ? m_pttChatDown : m_pttIrisDown) = true;
    (forChat ? m_pttUsedChat : m_pttUsedIris) = true;
    if (m_pttActive || !m_audio.isOpen()) return; // già in registrazione (l'altro gruppo, o un tasto in comune)
    if (!forChat) {
        // Il tasto di Iris mentre parla: si zittisce, vuoi dire qualcosa tu.
        m_tts.stop();
        m_cancel = true;
    }
    m_chat.setRecording(true);
    m_audio.startRecording();
    m_pttActive = true;
    if (!forChat) requestWarmUp(); // mentre parli il modello si prepara
}

void Assistant::pttUp(bool forChat) {
    std::vector<float> samples;
    bool usedIris = false, usedChat = false;
    {
        std::lock_guard<std::mutex> lock(m_audioMutex);
        (forChat ? m_pttChatDown : m_pttIrisDown) = false;
        if (!m_pttActive || m_pttChatDown || m_pttIrisDown) return; // un altro tasto è ancora premuto
        samples = m_audio.stopRecording();
        m_pttActive = false;
        m_pttEndedMs = nowMs();
        usedIris = m_pttUsedIris;
        usedChat = m_pttUsedChat;
    }
    m_chat.setRecording(false);
    // Solo il tasto della chat: va in chat (trascrive col vocabolario di Star Citizen, traduce, scrive).
    if (usedChat && !usedIris) {
        if (settings().chatEnabled) m_chat.dictate(std::move(samples));
        return;
    }
    if (SpeechUtils::voicedSeconds(samples, 0.008) < kMinVoicedSeconds) return;
    Utterance u;
    u.samples = std::move(samples);
    u.fromPtt = true;
    u.sharedKey = usedChat && usedIris; // tasto in comune: decide "Iris" detto o no
    m_pendingForIris++;
    {
        std::lock_guard<std::mutex> lock(m_speechMutex);
        m_utterances.push_back(std::move(u));
    }
    m_speechCv.notify_one();
}

void Assistant::importVoiceToChat() {
    if (settings().voiceToChatImported) return;
    std::string content;
    {
        std::ifstream f(AppPaths::voiceToChatSettingsPath(), std::ios::binary);
        if (f.is_open()) {
            std::stringstream b;
            b << f.rdbuf();
            content = b.str();
        }
    }
    // Il glossario si copia (quello di Voice to Chat non si tocca).
    AppPaths::ensureDirectoriesExist();
    const std::wstring mine = AppPaths::glossaryPath(), theirs = AppPaths::voiceToChatGlossaryPath();
    if (!fileExists(mine) && fileExists(theirs) && CopyFileW(theirs.c_str(), mine.c_str(), TRUE)) Log::info("Glossario di Voice to Chat copiato");
    updateSettings([&](AppSettings& s) {
        if (!content.empty()) s.importVoiceToChat(content);
        else s.voiceToChatImported = true;
    });
    if (content.empty()) {
        Log::info("Voice to Chat non trovato: chat di gioco con le impostazioni predefinite");
        return;
    }
    const AppSettings s = settings();
    std::string keys;
    for (const auto& t : s.chatTriggers) {
        const bool shared = std::find(s.triggers.begin(), s.triggers.end(), t) != s.triggers.end();
        keys += (keys.empty() ? "" : ", ") + HotkeyListener::describeTrigger(t) + (shared ? " (in comune con Iris)" : "");
    }
    Log::info("Impostazioni di Voice to Chat importate: tasti della chat " + (keys.empty() ? std::string("nessuno") : keys));
}

std::string Assistant::chatCommandText(const std::string& command) {
    // Minuscole solo ASCII: le lunghezze restano quelle del testo originale.
    std::string low = command;
    for (char& c : low) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    static const char* const prefixes[] = {
        "scrivi in chat", "scrivi nella chat", "scrivi sulla chat", "scrivi alla chat", "manda in chat", "manda nella chat",
        "mandi in chat", "invia in chat", "invia nella chat", "di' in chat", "dì in chat", "di in chat", "dici in chat",
        "scrivi ai giocatori", "scrivi agli altri", "messaggio in chat", "metti in chat",
    };
    size_t start = std::string::npos;
    for (const char* p : prefixes) {
        if (TextUtils::startsWith(low, p)) {
            start = std::strlen(p);
            break;
        }
    }
    if (start == std::string::npos) return "";
    std::string rest = command.substr(start);
    // "scrivi in chat: ...", "scrivi in chat che ..."
    size_t i = 0;
    while (i < rest.size() && (rest[i] == ' ' || rest[i] == ':' || rest[i] == ',' || rest[i] == ';' || rest[i] == '-')) ++i;
    rest = rest.substr(i);
    std::string restLow = rest;
    for (char& c : restLow) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    if (TextUtils::startsWith(restLow, "che ")) rest = rest.substr(4);
    rest = TextUtils::trim(rest);
    // Le virgolette intorno al messaggio ("scrivi in chat: «arrivo»") non vanno in chat.
    while (!rest.empty() && (rest.front() == '"' || rest.front() == '\'')) rest.erase(0, 1);
    while (!rest.empty() && (rest.back() == '"' || rest.back() == '\'')) rest.pop_back();
    return TextUtils::trim(rest);
}

std::string Assistant::memoryCommandText(const std::string& command) {
    std::string low = command;
    for (char& c : low) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    static const char* const prefixes[] = { "ricordati che", "ricordati:", "ricorda che", "ricorda:", "tieni a mente che", "segnati che",
                                            "memorizza che", "prendi nota che", "annotati che" };
    for (const char* p : prefixes) {
        if (!TextUtils::startsWith(low, p)) continue;
        std::string fact = command.substr(std::strlen(p));
        while (!fact.empty() && (fact.front() == ' ' || fact.front() == ':' || fact.front() == ',')) fact.erase(0, 1);
        fact = TextUtils::trim(fact);
        while (!fact.empty() && (fact.back() == '.' || fact.back() == '!')) fact.pop_back();
        return WakeWord::wordCount(fact) >= 2 ? fact : std::string();
    }
    return {};
}

void Assistant::speechLoop() {
    while (true) {
        Utterance u;
        {
            std::unique_lock<std::mutex> lock(m_speechMutex);
            m_speechCv.wait(lock, [&] { return m_stopping || !m_utterances.empty(); });
            if (m_stopping) return;
            u = std::move(m_utterances.front());
            m_utterances.pop_front();
        }
        const bool counted = u.fromPtt || (u.startedAwake && !u.startedWhileSpeaking);
        try {
            std::string text;
            const auto t0 = Clock::now();
            // Tasto in comune con la chat: anche i nomi di Star Citizen (potrebbe essere un messaggio per gli altri).
            if (m_whisper.isReady()) text = m_whisper.transcribe(u.samples, "it", gameActive() || u.sharedKey ? kWhisperHintGame : kWhisperHint);
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
            if (text.empty()) Log::info("Whisper (" + std::to_string(ms) + " ms): niente di comprensibile");
            else Log::info("Whisper (" + std::to_string(ms) + " ms): \"" + text + "\"");
            if (!text.empty()) {
                setLastHeard(text);
                handleTranscript(u, text);
            }
        } catch (const std::exception& e) {
            // Una frase andata storta non ferma l'ascolto delle prossime.
            Log::error(std::string("Trascrizione: errore interno (") + e.what() + ")");
        }
        if (counted) m_pendingForIris--;
    }
}

void Assistant::handleTranscript(const Utterance& u, const std::string& text) {
    const bool awake = u.fromPtt || (u.startedAwake && !u.startedWhileSpeaking);
    // Sentita mentre Iris parlava (o appena dopo) e uguale a quello che diceva: è la sua voce dalle casse.
    if (!u.fromPtt && (u.startedWhileSpeaking || u.startedAfterSpeaking) && isOwnEcho(text, !u.startedWhileSpeaking)) {
        Log::info("Eco della mia voce, ignorata: \"" + text + "\"");
        return;
    }
    WakeWord::Match m = WakeWord::detect(text);
    // Tasto in comune con la chat, senza dire "Iris" e col gioco davanti: è un messaggio per
    // gli altri giocatori. Fuori dal gioco resta per Iris (non si scrive nel browser o in Discord).
    if (u.sharedKey && !m.found && settings().chatEnabled && m_game.gameInForeground()) {
        Log::info("Per la chat (tasto in comune, gioco in primo piano, senza \"Iris\"): \"" + text + "\"");
        m_chat.sendText(text);
        return;
    }
    // Il pezzo di una frase detta prima ("Iris, imposta la rotta per..."), che aspetta il resto.
    std::string fragment;
    if (!m_pendingFragment.empty()) {
        if (nowMs() - m_pendingFragmentMs < kWakeWindowMs + 2000) fragment = m_pendingFragment;
        m_pendingFragment.clear();
    }
    // Solo "Iris" (o "Iris, ehm..."): ti ascolta, e se stava parlando si ferma.
    auto wakeUp = [&](const char* why) {
        Log::info(std::string(why) + ": \"" + text + "\"");
        if (m_busy || m_tts.isSpeaking()) {
            m_cancel = true;
            m_tts.stop();
        }
        m_tts.chime(TtsEngine::Chime::Wake);
        m_awakeUntilMs = nowMs() + kWakeWindowMs;
        requestWarmUp();
    };
    std::string command;
    if (m.found) {
        if (m.command.empty() || WakeWord::isHesitation(m.command)) {
            wakeUp("Chiamata");
            return;
        }
        command = m.command; // ricominciata con "Iris": il pezzo di prima non c'entra più
    } else if (awake) {
        // Senza "Iris", nella finestra di ascolto dopo una risposta: "Ehm.", "Integra...", "Poi..."
        // sono pezzi di chiacchiere (dal registro vero), non richieste. Col tasto per parlare invece sì.
        if (!u.fromPtt && (WakeWord::isHesitation(text) || (WakeWord::isUnfinished(text) && WakeWord::wordCount(text) <= 2))) {
            Log::info("Sentito (non una richiesta): \"" + text + "\"");
            if (!fragment.empty()) m_pendingFragment = fragment; // il pezzo di prima aspetta ancora
            return;
        }
        command = fragment.empty() ? text : fragment + " " + text;
    } else {
        Log::info("Sentito (non per Iris): \"" + text + "\"");
        return;
    }

    // La frase è rimasta a metà ("Iris, imposta la rotta per..." e una pausa): invece di chiedere un
    // pezzo al modello, il suono di ascolto e si aspetta il resto, che si attacca a questo.
    if (WakeWord::isUnfinished(command) && WakeWord::wordCount(command) <= 6 && !WakeWord::isStopCommand(command)) {
        m_pendingFragment = withoutTrailingDots(command);
        m_pendingFragmentMs = nowMs();
        wakeUp("Frase a metà, aspetto il resto");
        return;
    }

    if (WakeWord::isStopCommand(command)) {
        Log::info("Stop: \"" + text + "\"");
        stopSpeaking();
        m_awakeUntilMs = 0;
        return;
    }
    if (isNewConversationCommand(command)) {
        newConversation();
        if (settings().speechEnabled) say("Va bene, ricominciamo da capo.");
        return;
    }
    Log::info("Richiesta: \"" + command + "\"");
    dispatchCommand(command);
}

// --- Richieste ------------------------------------------------------------------------

void Assistant::sendText(const std::string& text) {
    const std::string t = TextUtils::trim(text);
    if (t.empty()) return;
    if (WakeWord::isStopCommand(t)) {
        stopSpeaking();
        return;
    }
    if (isNewConversationCommand(t)) {
        newConversation();
        return;
    }
    dispatchCommand(t);
}

void Assistant::dispatchCommand(const std::string& text) {
    // Una richiesta nuova interrompe quella in corso (e la voce).
    if (m_busy || m_tts.isSpeaking()) {
        m_cancel = true;
        m_tts.stop();
    }
    m_awakeUntilMs = 0;
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        m_jobs.push_back(text);
    }
    m_jobCv.notify_one();
}

void Assistant::stopSpeaking() {
    m_cancel = true;
    m_tts.stop();
}

void Assistant::newConversation() {
    m_cancel = true;
    m_tts.stop();
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        m_jobs.push_back(std::string("\x01reset"));
    }
    m_jobCv.notify_one();
}

void Assistant::testVoice() {
    AppSettings s = settings();
    m_tts.stop();
    say(s.userName.empty() ? "Ciao, sono Iris. Questa è la mia voce." : "Ciao " + s.userName + ", sono Iris. Questa è la mia voce.");
}

Agent::Persona Assistant::persona() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    Agent::Persona p;
    p.userName = m_settings.userName;
    p.memory = m_memory;
    return p;
}

void Assistant::workerLoop() {
    // COM su questo thread: lo usano alcune API di Windows chiamate dai comandi di gioco.
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    while (true) {
        std::string job;
        bool more = false;
        {
            std::unique_lock<std::mutex> lock(m_jobMutex);
            m_jobCv.wait(lock, [&] { return m_stopping || !m_jobs.empty(); });
            if (m_stopping) break;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
            more = !m_jobs.empty();
        }
        if (job == "\x01warm") {
            m_warmQueued = false;
            // Se intanto è arrivata una richiesta vera, la prepara lei.
            if (!more) {
                try {
                    warmUp();
                } catch (const std::exception& e) {
                    Log::warn(std::string("Preparazione del modello non riuscita: ") + e.what());
                }
            }
            continue;
        }
        m_cancel = false;
        if (job == "\x01reset") {
            m_agent.reset();
            addEntry(Entry::Kind::Info, "Nuova conversazione");
            continue;
        }
        // Una richiesta andata storta (errore interno) non deve bloccare Iris: si dice e si va avanti.
        try {
            processCommand(job);
        } catch (const std::exception& e) {
            Log::error(std::string("Richiesta non riuscita, errore interno: ") + e.what());
            m_busy = false;
            addEntry(Entry::Kind::Info, "Qualcosa è andato storto con questa richiesta (dettagli nel registro).");
            m_tts.chime(TtsEngine::Chime::Error);
        } catch (...) {
            Log::error("Richiesta non riuscita, errore interno sconosciuto");
            m_busy = false;
            m_tts.chime(TtsEngine::Chime::Error);
        }
    }
    CoUninitialize();
}

void Assistant::requestWarmUp() {
    if (!m_ready || m_stopping || m_busy || !m_llm.isReady()) return;
    if (m_warmQueued.exchange(true)) return; // già in coda
    {
        std::lock_guard<std::mutex> lock(m_jobMutex);
        m_jobs.push_back(std::string("\x01warm"));
    }
    m_jobCv.notify_one();
}

void Assistant::warmUp() {
    if (!m_ready || !m_llm.isReady()) return;
    const AppSettings s = settings();
    applyPersona();
    // La conversazione sta per ricominciare da capo (troppo silenzio): si prepara senza.
    m_agent.warmUp(&m_stopping, conversationExpired(s));
}

bool Assistant::conversationExpired(const AppSettings& s) const {
    return m_agent.exchanges() > 0 && Clock::now() - m_lastInteraction > std::chrono::minutes(s.conversationTimeoutMin);
}

bool Assistant::applyPersona() {
    Agent::Persona p = persona();
    if (gameActive()) p.game = m_game.profile().name;
    p.brief = briefReplies();
    m_agent.setPersona(p);
    return p.brief;
}

bool Assistant::gameActive() {
    return settings().gameEnabled && m_game.gameRunning();
}

bool Assistant::briefReplies() {
    const std::string style = settings().replyStyle;
    return style == "brevi" || (style == "gioco" && gameActive());
}

namespace {
    // Risposte brevi: quante parole si dicono al massimo (la prima frase si dice comunque).
    constexpr size_t kBriefWords = 14;

    size_t wordCount(const std::string& s) {
        size_t n = 0;
        bool inWord = false;
        for (unsigned char c : s) {
            const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r';
            if (!space && !inWord) ++n;
            inWord = !space;
        }
        return n;
    }

    // Comando di gioco in modalità breve: una o due parole, o solo il suono di conferma.
    std::string briefSpoken(const GameController::Result& r) {
        if (!r.brief.empty()) return r.brief;
        if (r.spoken.empty()) return "";
        if (wordCount(r.spoken) <= 2) return r.spoken; // "Carrello.", "Scudi su."
        return r.ok ? "" : "Non riuscito.";
    }
}

void Assistant::processCommand(const std::string& text) {
    const AppSettings s = settings();
    // Mentre Iris lavora il modello è suo: la traduzione della chat letta aspetta.
    struct IrisBusy {
        GameChat& chat;
        explicit IrisBusy(GameChat& c) : chat(c) { chat.setIrisBusy(true); }
        ~IrisBusy() { chat.setIrisBusy(false); }
    } irisBusy{ m_chat };
    // "Iris, scrivi in chat: arrivo tra due minuti": va nella chat del gioco, tradotto.
    const std::string chatText = s.chatEnabled ? chatCommandText(text) : std::string();
    if (!chatText.empty()) {
        addEntry(Entry::Kind::User, text);
        Log::info("Messaggio per la chat: \"" + chatText + "\"");
        m_chat.sendText(chatText);
        return;
    }
    // Mining: "che minerale è?" legge lo schermo, "signature 16960" decodifica il valore. Istantaneo, senza modello.
    if (s.miningEnabled && runMiningCommand(s, text)) return;
    // "Ricordati che il mio wingman si chiama Luca": in memoria subito, senza modello (il 7B a volte
    // scriveva lo strumento come testo, "remember: fact=...", e la voce lo leggeva senza salvare niente).
    const std::string fact = memoryCommandText(text);
    if (!fact.empty()) {
        addEntry(Entry::Kind::User, text);
        remember(fact);
        addEntry(Entry::Kind::Tool, "Me lo segno: " + fact);
        const std::string reply = briefReplies() ? "Segnato." : "Va bene, me lo ricordo.";
        addEntry(Entry::Kind::Iris, reply);
        if (s.speechEnabled) say(reply);
        else m_tts.chime(TtsEngine::Chime::Confirm);
        if (conversationExpired(s)) m_agent.reset();
        m_agent.noteAction(text, "salvato in memoria");
        m_lastInteraction = Clock::now();
        while (!m_stopping && !m_cancel && m_tts.isSpeaking()) Sleep(40);
        if (!m_cancel && s.followUpSeconds > 0) m_awakeUntilMs = nowMs() + kEchoGuardMs + s.followUpSeconds * 1000LL;
        return;
    }
    // Star Citizen aperto: prima il dizionario dei comandi (istantaneo, funziona anche col modello ancora in caricamento).
    if (s.gameEnabled) {
        m_game.reloadIfChanged();
        if (m_game.gameRunning()) {
            const Cmd::Match gm = m_game.match(text);
            if (gm.found) {
                runGameCommand(text, gm);
                return;
            }
            m_game.noteUnrecognized(text, gm);
        }
    }
    if (!m_llm.isReady()) {
        addEntry(Entry::Kind::User, text);
        addEntry(Entry::Kind::Info, "Sto ancora caricando i modelli: riprova tra qualche secondo.");
        return;
    }
    // Dopo tanto silenzio si ricomincia da capo (le domande di prima non c'entrano più).
    if (conversationExpired(s)) {
        m_agent.reset();
        addEntry(Entry::Kind::Info, "Nuova conversazione");
    }
    m_lastInteraction = Clock::now();

    addEntry(Entry::Kind::User, text);
    m_tts.stop();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_busyText = "Ci penso...";
        m_speakingText.clear();
    }
    m_busy = true;
    const bool brief = applyPersona();

    size_t irisEntry = (size_t)-1;
    auto lastUpdate = Clock::now() - std::chrono::seconds(1);
    size_t spokenWords = 0, spokenSentences = 0;
    Agent::Callbacks cb;
    cb.onSentence = [&](const std::string& sentence) {
        if (!s.speechEnabled || m_cancel) return;
        // Brevi: la prima frase sì, poi solo finché si resta in poche parole (il resto è scritto nella conversazione).
        const size_t words = wordCount(sentence);
        if (brief && spokenSentences > 0 && spokenWords + words > kBriefWords) return;
        spokenWords += words;
        spokenSentences++;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_speakingText = sentence;
        }
        say(SpeechText::speakable(sentence));
    };
    cb.onTool = [&](const std::string& what) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_busyText = what;
        }
        addEntry(Entry::Kind::Tool, what);
    };
    cb.onText = [&](const std::string& partial) {
        if (partial.empty()) return;
        if (irisEntry == (size_t)-1) {
            irisEntry = addEntry(Entry::Kind::Iris, partial, true);
            return;
        }
        auto now = Clock::now();
        if (now - lastUpdate < std::chrono::milliseconds(80)) return; // la finestra non serve ridisegnarla a ogni parola
        lastUpdate = now;
        updateEntry(irisEntry, partial, true);
    };

    std::string answer;
    m_requestText = text;
    m_requestGameCommands = 0;
    m_requestGameFailed = false;
    Agent::Result r = m_agent.ask(text, cb, &m_cancel, answer);
    m_busy = false;
    switch (r) {
    case Agent::Result::Ok:
        if (irisEntry == (size_t)-1) irisEntry = addEntry(Entry::Kind::Iris, answer);
        else updateEntry(irisEntry, answer, false);
        break;
    case Agent::Result::Cancelled:
        if (irisEntry != (size_t)-1) updateEntry(irisEntry, (answer.empty() ? std::string("...") : answer) + " (interrotta)", false);
        return; // niente finestra di ascolto: è arrivata un'altra richiesta, o "basta"
    case Agent::Result::Error: {
        const std::string sorry = "Scusa, qualcosa è andato storto. Riprova.";
        if (irisEntry != (size_t)-1) updateEntry(irisEntry, answer, false);
        addEntry(Entry::Kind::Info, "Errore del modello (dettagli nel registro).");
        if (s.speechEnabled) say(sorry);
        break;
    }
    }
    // Risposte a voce spente: l'unica conferma è il suono, come per i comandi istantanei (il testo resta scritto).
    if (!s.speechEnabled) {
        if (r == Agent::Result::Error || m_agent.lastUnfulfilled()) m_tts.chime(TtsEngine::Chime::Error);
        else if (m_requestGameCommands > 0) m_tts.chime(m_requestGameFailed ? TtsEngine::Chime::Error : TtsEngine::Chime::Confirm);
    }
    Log::info("Risposta: \"" + answer + "\"");

    // Finita la voce, resta in ascolto qualche secondo: puoi rispondere senza dire "Iris".
    while (!m_stopping && !m_cancel && m_tts.isSpeaking()) Sleep(40);
    if (!m_cancel && s.followUpSeconds > 0) m_awakeUntilMs = nowMs() + kEchoGuardMs + s.followUpSeconds * 1000LL;
    m_lastInteraction = Clock::now();
}

void Assistant::say(const std::string& text) {
    if (TextUtils::trim(text).empty()) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_recentSpoken.push_back({ nowMs(), WakeWord::normalize(text) });
        while (m_recentSpoken.size() > 12) m_recentSpoken.pop_front();
    }
    m_tts.speak(text);
}

bool Assistant::isOwnEcho(const std::string& heard, bool strict) {
    const std::string h = WakeWord::normalize(heard);
    if (h.empty()) return false;
    const long long now = nowMs();
    std::vector<std::string> said;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [when, text] : m_recentSpoken) {
            if (now - when <= 60000) said.push_back(text);
        }
    }
    // Anche con qualche parola capita male ("Ciao Rebo, sono Iris" per "Ciao REVO, sono Iris").
    return SpeechUtils::soundsLikeEcho(h, said, strict);
}

// --- Gioco --------------------------------------------------------------------------------

void Assistant::runGameCommand(const std::string& text, const Cmd::Match& match) {
    const AppSettings s = settings();
    addEntry(Entry::Kind::User, text);
    m_tts.stop();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_busyText = m_game.profile().name + ": " + match.phrase;
        m_speakingText.clear();
    }
    m_busy = true;
    char score[16];
    std::snprintf(score, sizeof(score), "%d%%", (int)(match.score * 100 + 0.5));
    Log::info("Comando di gioco: \"" + match.phrase + "\" (" + score + ")");
    const bool brief = briefReplies();
    auto speak = [&](const std::string& t) {
        if (s.speechEnabled && !t.empty()) say(t);
    };
    // Brevi: niente annuncio prima ("Calcolo la rotta per..."), alla fine una o due parole o il suono.
    auto announce = [&](const std::string& t) {
        if (!brief) speak(t);
    };
    const GameController::Result r = m_game.execute(match, announce, &m_cancel);
    m_busy = false;
    addEntry(Entry::Kind::Tool, "Comando di gioco: " + r.shown + " («" + match.phrase + "», " + score + ")");
    const std::string spoken = brief ? briefSpoken(r) : r.spoken;
    if (!r.spoken.empty()) addEntry(Entry::Kind::Iris, r.spoken); // per intero, scritto: i dettagli restano leggibili
    if (!spoken.empty()) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_speakingText = spoken;
        }
        speak(spoken);
    }
    if (spoken.empty() || !s.speechEnabled) m_tts.chime(r.ok ? TtsEngine::Chime::Confirm : TtsEngine::Chime::Error);
    // Alla prossima domanda il modello sa cosa è appena successo: dal registro vero, "Riprova!" o
    // "È attiva." dopo una rotta ricevevano risposte a caso ("Sono attiva e pronta...").
    const std::string intent = match.command.intent;
    if (intent != "repeat" && intent != "toggle_dry_run") {
        if (conversationExpired(s)) m_agent.reset();
        // A parole, senza "Fatto:" né JSON: il modello li copierebbe nelle sue risposte.
        const std::string what = r.spoken.empty() ? r.shown : r.spoken;
        m_agent.noteAction(text, std::string(r.ok ? "eseguito" : "non riuscito") + (what.empty() ? "" : " (" + what + ")"));
    }
    // Come dopo una risposta: qualche secondo per il comando successivo senza dire "Iris".
    while (!m_stopping && !m_cancel && m_tts.isSpeaking()) Sleep(40);
    if (!m_cancel && s.followUpSeconds > 0) m_awakeUntilMs = nowMs() + kEchoGuardMs + s.followUpSeconds * 1000LL;
    m_lastInteraction = Clock::now();
}

void Assistant::testGameCommand(const std::string& text) {
    const std::string t = TextUtils::trim(text);
    if (t.empty()) return;
    if (!m_game.gameRunning()) {
        addEntry(Entry::Kind::User, t);
        addEntry(Entry::Kind::Info, m_game.profile().name + " non è aperto: comando non eseguito.");
        return;
    }
    dispatchCommand(t);
}

std::string Assistant::telemetryStatus() const {
    if (!settings().gameTelemetryEnabled) return "Spenta: Iris preme i tasti senza guardare com'è la nave.";
    return m_telemetry.statusText();
}

void Assistant::applyTelemetry(const AppSettings& s) {
    if (s.gameTelemetryEnabled && !m_telemetry.running()) {
        m_telemetry.start();
        Log::info("Telemetria di Star Citizen: accesa (solo lettura, 127.0.0.1:2942)");
    } else if (!s.gameTelemetryEnabled && m_telemetry.running()) {
        m_telemetry.stop();
        Log::info("Telemetria di Star Citizen: spenta");
    }
}

std::vector<std::string> Assistant::extraToolDefinitions() {
    std::vector<std::string> tools;
    if (gameActive()) tools.push_back(m_game.toolDefinition());
    using json = nlohmann::json;
    tools.push_back(json{ { "type", "function" },
                          { "function",
                            { { "name", "refinery_timer" },
                              { "description", "Star Citizen refinery work orders: start a countdown that alerts the user when an order is ready, "
                                               "list the running ones (time left), or remove one. Use it for 'avvisami quando la raffineria finisce', "
                                               "'quanto manca alla raffineria'." },
                              { "parameters",
                                { { "type", "object" },
                                  { "properties",
                                    { { "action", { { "type", "string" }, { "enum", { "add", "list", "remove" } } } },
                                      { "duration", { { "type", "string" }, { "description", "add: time left as said by the user, e.g. '3 ore e 20 minuti', '2h15'" } } },
                                      { "place", { { "type", "string" }, { "description", "station/refinery name, if said" } } },
                                      { "note", { { "type", "string" }, { "description", "add: material or note, if said" } } } } },
                                  { "required", { "action" } } } } } } }
                        .dump());
    if (settings().gameLogEnabled) {
        tools.push_back(json{ { "type", "function" },
                              { "function",
                                { { "name", "game_status" },
                                  { "description", "What Iris knows from the Star Citizen game log: active contracts and objectives, zone (armistice, "
                                                   "monitored space, jurisdiction, last location), injuries and status effects, last ship flown, "
                                                   "session counters. Use it for questions about missions, where the user is, or their health." },
                                  { "parameters", { { "type", "object" }, { "properties", json::object() } } } } } }
                            .dump());
    }
    return tools;
}

bool Assistant::runExtraTool(const std::string& name, const std::string& argumentsJson, const std::atomic<bool>* cancel, std::string& result) {
    if (name == "refinery_timer") {
        result = refineryTool(argumentsJson);
        return true;
    }
    if (name == "game_status") {
        result = gameStatusText();
        return true;
    }
    if (name != "game_command") return false;
    m_requestGameCommands++;
    if (!gameActive()) {
        m_requestGameFailed = true;
        result = "Errore: il gioco non è aperto (o i comandi di gioco sono spenti).";
        return true;
    }
    nlohmann::json a = nlohmann::json::parse(argumentsJson, nullptr, false);
    auto field = [&](const char* k) { return a.is_object() && a.contains(k) && a[k].is_string() ? TextUtils::trim(a[k].get<std::string>()) : std::string(); };
    const std::string command = field("command");
    std::string destination = field("destination"), state = field("state");
    // game_command("press:weapons", "on"): il verso finito al posto della destinazione.
    if (state.empty() && !destination.empty() && !TextUtils::startsWith(command, "set_route")) {
        state = destination;
        destination.clear();
    }
    const bool speech = settings().speechEnabled && !briefReplies(); // brevi: niente annuncio, parla solo la risposta finale
    // Come i comandi istantanei: il verso (state, o la richiesta dell'utente) e la telemetria decidono se premere.
    const GameController::Result r = m_game.executeById(command, destination, [&](const std::string& t) {
        if (speech && !t.empty()) say(t);
    }, cancel, state, m_requestText);
    if (!r.ok) m_requestGameFailed = true;
    addEntry(Entry::Kind::Tool, "Comando di gioco: " + r.shown);
    result = gameToolResult(r);
    return true;
}

// --- Memoria --------------------------------------------------------------------------------

void Assistant::loadMemory() {
    std::ifstream f(AppPaths::memoryPath(), std::ios::binary);
    std::vector<std::string> lines;
    if (f.is_open()) {
        std::stringstream ss;
        ss << f.rdbuf();
        std::string content = ss.str();
        if (TextUtils::startsWith(content, "\xEF\xBB\xBF")) content.erase(0, 3);
        for (const auto& line : TextUtils::splitLines(content)) {
            std::string t = TextUtils::trim(line);
            if (!t.empty() && t[0] != '#') lines.push_back(t);
        }
    }
    // Le ultime 40: il prompt non deve diventare enorme.
    if (lines.size() > 40) lines.erase(lines.begin(), lines.end() - 40);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_memory = lines;
}

void Assistant::remember(const std::string& fact) {
    AppPaths::ensureDirectoriesExist();
    {
        std::ofstream f(AppPaths::memoryPath(), std::ios::binary | std::ios::app);
        if (f.is_open()) f << TextUtils::trim(fact) << "\r\n";
    }
    loadMemory();
    Log::info("Memoria: " + fact);
}

// --- Mining -------------------------------------------------------------------------

bool Assistant::runMiningCommand(const AppSettings& s, const std::string& text) {
    const Mining::VoiceCommand vc = Mining::parseVoice(text);
    if (vc.kind == Mining::VoiceKind::None) return false;
    addEntry(Entry::Kind::User, text);
    if (vc.kind == Mining::VoiceKind::Scan) {
        if (s.miningRegionW <= 0 || s.miningRegionH <= 0) {
            addEntry(Entry::Kind::Info, "Mining: scegli prima la zona da leggere (pagina Mining).");
            m_tts.chime(TtsEngine::Chime::Error);
            return true;
        }
        m_mining.scan("voce");
        addEntry(Entry::Kind::Tool, "Mining: leggo la signature, il risultato è a schermo.");
    } else {
        m_mining.submitValue(vc.value, "voce");
        const Mining::Decoded d = Mining::decodeValue(vc.value, m_mining.materials(), s.miningMaxQuantity);
        addEntry(Entry::Kind::Tool, "Mining: " + Mining::summary(d));
    }
    // Il risultato si legge a schermo: Iris non parla, solo il suono di conferma.
    m_tts.chime(TtsEngine::Chime::Confirm);
    return true;
}

void Assistant::applyMiningKeys(const AppSettings& s) {
    std::vector<HotkeyListener::Action> actions;
    if (s.miningEnabled) {
        actions.push_back({ s.miningScanTriggers, [this]() { m_mining.scan("tasto"); } });
        actions.push_back({ s.miningManualTriggers, [this]() { m_mining.beginManualInput(); } });
    }
    actions.push_back({ s.miningBorderTriggers, [this]() { updateSettings([](AppSettings& x) { x.miningShowBorder = !x.miningShowBorder; }); } });
    actions.push_back({ s.miningToggleTriggers, [this]() {
                           bool on = false;
                           updateSettings([&](AppSettings& x) {
                               x.miningEnabled = !x.miningEnabled;
                               on = x.miningEnabled;
                           });
                           m_tts.chime(on ? TtsEngine::Chime::Confirm : TtsEngine::Chime::Error);
                       } });
    // La ruota: la apre e la chiude la finestra (thread dell'interfaccia).
    if (s.quickBarEnabled) {
        actions.push_back({ s.quickBarTriggers, [this]() { notify(Event::QuickBar); } });
        actions.push_back({ s.hideAllTriggers, [this]() { notify(Event::HideAll); } });
    }
    m_hotkeys.setActions(std::move(actions));
}

// --- Diario di bordo (Game.log) ---------------------------------------------------------------

void Assistant::applyGameLog(const AppSettings& s) {
    if (s.gameLogEnabled && s.gameLogAccepted) {
        m_gameLog.start(TextUtils::utf8ToWide(s.gameLogPath), [this](const GameLog::Event& e, bool live) { onGameLogEvent(e, live); },
                        [this]() { notify(Event::GameLog); });
        Log::info("Diario di bordo: lettura del Game.log attivata dall'utente (avviso accettato)");
    } else if (m_gameLog.running()) {
        m_gameLog.stop();
        Log::info("Diario di bordo: lettura del Game.log spenta");
    }
    notify(Event::GameLog);
}

namespace {
    // "Mese Scoperta RSI: Liv. Giallo - Supporta Nave" -> "Liv. Giallo - Supporta Nave": a voce basta l'ultima parte.
    std::string shortName(const std::string& name) {
        const size_t c = name.rfind(": ");
        return c == std::string::npos ? name : name.substr(c + 2);
    }
}

void Assistant::onGameLogEvent(const GameLog::Event& e, bool live) {
    if (!live) return; // la rilettura della sessione già scritta non si annuncia
    const AppSettings s = settings();
    std::string text;
    using GameLog::Kind;
    switch (e.kind) {
    case Kind::Contract:
        if (!s.gameLogSpeakContracts) break;
        if (e.action == "accepted") text = "Contratto accettato: " + shortName(e.subject) + ".";
        else if (e.action == "completed") text = "Contratto completato: " + shortName(e.subject) + ".";
        else if (e.action == "failed") text = "Contratto fallito: " + shortName(e.subject) + ".";
        else if (e.action == "refused") text = TextUtils::containsIgnoreCase(e.subject, "limit") ? "Contratto rifiutato: hai troppi contratti attivi." : "Contratto non accettato.";
        break;
    case Kind::Health:
        if (!s.gameLogSpeakHealth) break;
        if (e.action == "injury") text = "Attenzione: " + TextUtils::toLower(e.subject) + (e.detail.empty() ? "" : ", " + e.detail) + ".";
        else if (e.action == "effect") {
            if (e.subject == "disidratato") text = "Sei disidratato: bevi qualcosa.";
            else if (e.subject == "affamato" || e.subject == "fame") text = "Hai fame: mangia qualcosa.";
            else if (e.subject == "sete") text = "Hai sete: bevi qualcosa.";
            else text = "Attenzione: " + e.subject + ".";
        } else if (e.action == "emergency") text = "Soccorsi in arrivo.";
        break;
    case Kind::Zone:
        if (!s.gameLogSpeakZones) break;
        if (e.action == "armistice_in") text = "Zona di armistizio.";
        else if (e.action == "armistice_out") text = "Fuori dalla zona di armistizio.";
        else if (e.action == "monitored_out") text = "Fuori dallo spazio monitorato.";
        else if (e.action == "monitored_down") text = "Spazio monitorato disattivato.";
        else if (e.action == "monitored_up") text = "Spazio monitorato ripristinato.";
        else if (e.action == "private_in") text = "Proprietà privata.";
        break;
    case Kind::Party:
        if (s.gameLogSpeakParty && e.action == "qt") text = e.subject + " è in quantum verso di te.";
        break;
    default:
        break;
    }
    if (!text.empty() && s.speechEnabled) say(text);
}

std::string Assistant::gameStatusText() {
    const AppSettings s = settings();
    if (!s.gameLogEnabled) return "Il diario di bordo (lettura del Game.log) è spento: l'utente può attivarlo nella pagina Diario di bordo.";
    const GameLog::State st = m_gameLog.state();
    const GameLog::Watcher::Status ws = m_gameLog.status();
    std::string out;
    if (!ws.found) out += "Game.log non trovato (il gioco non è installato dove lo cerco o non è mai partito). ";
    if (!st.handle.empty()) out += "Giocatore: " + st.handle + ". ";
    if (st.contracts.empty()) out += "Nessun contratto in corso. ";
    else {
        out += std::to_string(st.contracts.size()) + " contratti in corso: ";
        for (size_t i = 0; i < st.contracts.size(); ++i) out += (i ? "; " : "") + st.contracts[i].name;
        out += ". ";
    }
    if (!st.objectives.empty()) {
        out += "Obiettivi: ";
        for (size_t i = 0; i < st.objectives.size(); ++i) out += (i ? "; " : "") + st.objectives[i].text;
        out += ". ";
    }
    if (!st.jurisdiction.empty()) out += "Giurisdizione: " + st.jurisdiction + ". ";
    if (!st.location.empty()) out += "Ultima località: " + st.location + ". ";
    if (st.armistice >= 0) out += st.armistice ? "In zona di armistizio. " : "Fuori dalle zone di armistizio. ";
    if (st.monitored >= 0) out += st.monitored ? "In spazio monitorato. " : "Fuori dallo spazio monitorato. ";
    if (!st.lastShip.empty()) out += "Ultima nave pilotata: " + st.lastShip + ". ";
    const long long now = (long long)std::time(nullptr);
    std::string health;
    for (const auto& m : st.health) {
        if (m.epoch && now - m.epoch > 30 * 60) continue; // le ferite di più di mezz'ora fa non contano più
        health += (health.empty() ? "" : "; ") + m.text;
    }
    if (!health.empty()) out += "Salute: " + health + ". ";
    out += "Sessione: " + std::to_string(st.completed) + " contratti completati, " + std::to_string(st.failed) + " falliti.";
    return out;
}

std::string Assistant::operatorName() {
    const std::string handle = settings().gameLogEnabled ? m_gameLog.state().handle : std::string();
    return handle.empty() ? settings().userName : handle;
}

std::string Assistant::knownPlace() {
    if (!settings().gameLogEnabled) return {};
    const GameLog::State st = m_gameLog.state();
    return !st.location.empty() ? st.location : st.jurisdiction;
}

// --- Raffineria --------------------------------------------------------------------------------

void Assistant::tickRefinery() {
    const long long now = (long long)std::time(nullptr);
    const std::vector<Refinery::Job> done = m_refinery.takeFinished(now);
    if (done.empty()) return;
    const AppSettings s = settings();
    for (const auto& j : done) {
        const std::string where = j.place.empty() ? "" : " a " + j.place;
        addEntry(Entry::Kind::Tool, "Raffineria: ordine pronto" + where + (j.note.empty() ? "" : " (" + j.note + ")"));
        // Finito mentre Iris era spenta da un pezzo: solo scritto, niente voce all'avvio.
        // Finito con il PC sospeso (Iris accesa): la voce sì, appena il PC si risveglia.
        if (j.beforeStart && now - j.end > 10 * 60) continue;
        if (s.refinerySpeak && s.speechEnabled) say("Ordine di raffineria pronto" + where + ".");
        else m_tts.chime(TtsEngine::Chime::Confirm);
    }
    notify(Event::Refinery);
}

std::string Assistant::refineryTool(const std::string& argumentsJson) {
    nlohmann::json a = nlohmann::json::parse(argumentsJson, nullptr, false);
    auto field = [&](const char* k) { return a.is_object() && a.contains(k) && a[k].is_string() ? TextUtils::trim(a[k].get<std::string>()) : std::string(); };
    const std::string action = field("action");
    const long long now = (long long)std::time(nullptr);
    if (action == "add") {
        const auto seconds = Refinery::parseDuration(field("duration"));
        if (!seconds) return "Errore: durata non capita (\"" + field("duration") + "\"). Chiedi quanto manca, per esempio \"3 ore e 20 minuti\".";
        m_refinery.add(field("place"), field("note"), *seconds, now);
        addEntry(Entry::Kind::Tool, "Raffineria: timer " + Refinery::formatRemaining(*seconds) + (field("place").empty() ? "" : " a " + field("place")));
        notify(Event::Refinery);
        return "Fatto: ti avviso tra " + Refinery::spokenDuration(*seconds) + (field("place").empty() ? "" : " (" + field("place") + ")") + ".";
    }
    std::vector<Refinery::Job> jobs = m_refinery.jobs();
    if (action == "remove") {
        const std::string place = field("place");
        for (const auto& j : jobs) {
            if (place.empty() ? j.done(now) : TextUtils::containsIgnoreCase(j.place, place)) {
                m_refinery.remove(j.id);
                notify(Event::Refinery);
                return "Tolto il timer" + (j.place.empty() ? std::string() : " di " + j.place) + ".";
            }
        }
        return "Errore: nessun timer da togliere" + (place.empty() ? std::string() : " per " + place) + ".";
    }
    if (jobs.empty()) return "Nessun ordine di raffineria in corso.";
    std::string out = std::to_string(jobs.size()) + (jobs.size() == 1 ? " ordine: " : " ordini: ");
    for (size_t i = 0; i < jobs.size(); ++i) {
        const auto& j = jobs[i];
        out += (i ? "; " : "") + (j.place.empty() ? std::string("senza nome") : j.place) + (j.note.empty() ? "" : " (" + j.note + ")") + ", " +
               (j.done(now) ? std::string("pronto") : "pronto tra " + Refinery::spokenDuration(j.end - now));
    }
    return out + ".";
}
