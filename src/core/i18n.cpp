#include "betteram/core/i18n.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <utility>

namespace betteram::core {

namespace {

using json = nlohmann::json;

bool is_ascii_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

char to_lower_ascii(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

std::string normalize_lang_tag(std::string_view tag) {
    while (!tag.empty() && is_ascii_space(tag.front())) {
        tag.remove_prefix(1u);
    }
    while (!tag.empty() && is_ascii_space(tag.back())) {
        tag.remove_suffix(1u);
    }
    std::string out;
    out.reserve(tag.size());
    for (char ch : tag) {
        if (ch == '_') {
            out.push_back('-');
        } else {
            out.push_back(to_lower_ascii(ch));
        }
    }
    return out;
}

std::string strip_utf8_bom(std::string_view sv) {
    if (sv.size() >= 3u &&
        static_cast<unsigned char>(sv[0]) == 0xEFu &&
        static_cast<unsigned char>(sv[1]) == 0xBBu &&
        static_cast<unsigned char>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
    }
    return std::string(sv);
}

std::filesystem::path default_betteram_home_dir() {
    std::filesystem::path base;
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "USERPROFILE") == 0 && raw != nullptr) {
        if (raw[0] != '\0') {
            base = std::filesystem::path(raw);
        }
        std::free(raw);
    }
#else
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        base = std::filesystem::path(home);
    }
#endif
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec);
    }
    return base / ".betteram";
}

} // namespace

LocalizationManager::LocalizationManager() {
    init_builtin_catalogs();
}

LocalizationManager& LocalizationManager::instance() {
    static LocalizationManager mgr;
    return mgr;
}

std::filesystem::path LocalizationManager::default_locales_dir() {
    return default_betteram_home_dir() / "locales";
}

void LocalizationManager::init_builtin_catalogs() {
    languages_ = {
        LanguageInfo{"en", "English", "English", false},
        LanguageInfo{"ar", "العربية", "Arabic", true},
        LanguageInfo{"es", "Español", "Spanish", false},
        LanguageInfo{"fr", "Français", "French", false},
        LanguageInfo{"de", "Deutsch", "German", false},
        LanguageInfo{"pt", "Português", "Portuguese", false},
        LanguageInfo{"it", "Italiano", "Italian", false},
        LanguageInfo{"ru", "Русский", "Russian", false},
        LanguageInfo{"ja", "日本語", "Japanese", false},
        LanguageInfo{"ko", "한국어", "Korean", false},
        LanguageInfo{"zh-CN", "简体中文", "Chinese (Simplified)", false},
    };

    auto register_pack = [this](
                             const char* lang_code,
                             std::initializer_list<std::pair<const char*, const char*>> entries) {
        StringTable& table = builtin_[lang_code];
        for (const auto& [k, v] : entries) {
            table.emplace(k, v);
        }
    };

    // 1. English (en)
    register_pack("en", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Visual, Acoustic DSP & DJ Studio"},
        {"tab.all", "All"},
        {"tab.themes", "Themes"},
        {"tab.fx", "FX"},
        {"tab.eq", "EQ"},
        {"tab.bundles", "Bundles"},
        {"tab.studio", "Studio"},
        {"tab.stats_social", "Stats & Social"},
        {"tab.dj_lab", "DJ Lab"},
        {"btn.enable", "Enable"},
        {"btn.disable", "Disable"},
        {"btn.reset", "Reset"},
        {"btn.apply", "Apply"},
        {"btn.save", "Save"},
        {"btn.refresh", "Refresh"},
        {"btn.export", "Export"},
        {"btn.record", "Record"},
        {"btn.stop_rec", "Stop Recording"},
        {"btn.build_set", "Build Optimal Set"},
        {"btn.add_cue", "Add Cue"},
        {"btn.clear", "Clear"},
        {"sec.custom_themes", "Custom Themes"},
        {"sec.discord", "Discord Rich Presence"},
        {"sec.lastfm", "Last.fm Scrobbling"},
        {"sec.listening_stats", "Listening Stats"},
        {"sec.new_releases", "New Releases Radar"},
        {"sec.device_auto_eq", "Per-Device Auto-EQ"},
        {"sec.desktop_lyrics", "Desktop Lyrics Overlay"},
        {"sec.visualizer", "Audio Visualizer"},
        {"sec.hotkeys_tray", "Global Hotkeys & System Tray"},
        {"sec.dj_set_builder", "Smart DJ Set Builder"},
        {"sec.cue_ab_loops", "Cue Markers & A-B Loops"},
        {"sec.mixtape_recorder", "Mixtape Recorder"},
        {"sec.language", "Language"},
        {"sec.compat_status", "Compatibility Status"},
        {"status.active", "Active"},
        {"status.inactive", "Inactive"},
        {"status.enabled", "Enabled"},
        {"status.disabled", "Disabled"},
        {"status.ready", "Ready"},
        {"status.recording", "Recording"},
        {"status.saved", "Saved"},
        {"status.loading", "Loading..."},
        {"status.error", "Error"},
        {"status.connected", "Connected"},
        {"status.disconnected", "Disconnected"},
        {"status.no_tracks", "No analyzed tracks yet"},
        {"status.compatible", "Compatible"},
        {"status.incompatible", "Incompatible"},
        {"dj.curve.warmup", "Warm-Up Build"},
        {"dj.curve.peak", "Peak-Time Club"},
        {"dj.curve.chill", "Chill Wind-Down"},
        {"dj.best_next", "Best Next Tracks"},
        {"dj.avg_compat", "Avg Compatibility"},
        {"dj.avg_bpm_jump", "Avg BPM Jump"},
    });

    // 2. Arabic (ar, RTL)
    register_pack("ar", {
        {"app.title", "كادينس إكستشينج"},
        {"app.subtitle", "استوديو المؤثرات البصرية والصوتية والدي جي"},
        {"tab.all", "الكل"},
        {"tab.themes", "السمات"},
        {"tab.fx", "المؤثرات"},
        {"tab.eq", "المعادل"},
        {"tab.bundles", "الحزم"},
        {"tab.studio", "الاستوديو"},
        {"tab.stats_social", "الإحصائيات والتواصل"},
        {"tab.dj_lab", "مختبر الدي جي"},
        {"btn.enable", "تفعيل"},
        {"btn.disable", "تعطيل"},
        {"btn.reset", "إعادة ضبط"},
        {"btn.apply", "تطبيق"},
        {"btn.save", "حفظ"},
        {"btn.refresh", "تحديث"},
        {"btn.export", "تصدير"},
        {"btn.record", "تسجيل"},
        {"btn.stop_rec", "إيقاف التسجيل"},
        {"btn.build_set", "بناء مجموعة مثالية"},
        {"btn.add_cue", "إضافة علامة"},
        {"btn.clear", "مسح"},
        {"sec.custom_themes", "السمات المخصصة"},
        {"sec.discord", "حالة ديسكورد الغنية"},
        {"sec.lastfm", "تتبع Last.fm"},
        {"sec.listening_stats", "إحصائيات الاستماع"},
        {"sec.new_releases", "رادار الإصدارات الجديدة"},
        {"sec.device_auto_eq", "المعادل التلقائي لكل جهاز"},
        {"sec.desktop_lyrics", "كلمات الأغاني على سطح المكتب"},
        {"sec.visualizer", "العارض الصوتي"},
        {"sec.hotkeys_tray", "الاختصارات العامة وشريط النظام"},
        {"sec.dj_set_builder", "منشئ مجموعات الدي جي الذكي"},
        {"sec.cue_ab_loops", "علامات الإشارة وحلقات A-B"},
        {"sec.mixtape_recorder", "مسجل الميكس تيب"},
        {"sec.language", "اللغة"},
        {"sec.compat_status", "حالة التوافق"},
        {"status.active", "نشط"},
        {"status.inactive", "غير نشط"},
        {"status.enabled", "مفعّل"},
        {"status.disabled", "معطّل"},
        {"status.ready", "جاهز"},
        {"status.recording", "جارٍ التسجيل"},
        {"status.saved", "تم الحفظ"},
        {"status.loading", "جارٍ التحميل..."},
        {"status.error", "خطأ"},
        {"status.connected", "متصل"},
        {"status.disconnected", "غير متصل"},
        {"status.no_tracks", "لا توجد مقاطع محللة بعد"},
        {"status.compatible", "متوافق"},
        {"status.incompatible", "غير متوافق"},
        {"dj.curve.warmup", "تصاعد تدريجي"},
        {"dj.curve.peak", "ذروة النادي"},
        {"dj.curve.chill", "تهدئة مريحة"},
        {"dj.best_next", "أفضل المقاطع التالية"},
        {"dj.avg_compat", "متوسط التوافق"},
        {"dj.avg_bpm_jump", "متوسط قفزة الإيقاع"},
    });

    // 3. Spanish (es)
    register_pack("es", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Estudio Visual, DSP Acústico y DJ"},
        {"tab.all", "Todo"},
        {"tab.themes", "Temas"},
        {"tab.fx", "Efectos"},
        {"tab.eq", "Ecualizador"},
        {"tab.bundles", "Paquetes"},
        {"tab.studio", "Estudio"},
        {"tab.stats_social", "Estadísticas y Social"},
        {"tab.dj_lab", "Laboratorio DJ"},
        {"btn.enable", "Activar"},
        {"btn.disable", "Desactivar"},
        {"btn.reset", "Restablecer"},
        {"btn.apply", "Aplicar"},
        {"btn.save", "Guardar"},
        {"btn.refresh", "Actualizar"},
        {"btn.export", "Exportar"},
        {"btn.record", "Grabar"},
        {"btn.stop_rec", "Detener grabación"},
        {"btn.build_set", "Crear set óptimo"},
        {"btn.add_cue", "Añadir cue"},
        {"btn.clear", "Limpiar"},
        {"sec.custom_themes", "Temas personalizados"},
        {"sec.discord", "Presencia en Discord"},
        {"sec.lastfm", "Scrobbling de Last.fm"},
        {"sec.listening_stats", "Estadísticas de escucha"},
        {"sec.new_releases", "Radar de lanzamientos"},
        {"sec.device_auto_eq", "Auto-EQ por dispositivo"},
        {"sec.desktop_lyrics", "Letras en el escritorio"},
        {"sec.visualizer", "Visualizador de audio"},
        {"sec.hotkeys_tray", "Atajos globales y bandeja"},
        {"sec.dj_set_builder", "Constructor inteligente de sets DJ"},
        {"sec.cue_ab_loops", "Marcadores Cue y bucles A-B"},
        {"sec.mixtape_recorder", "Grabadora de mixtape"},
        {"sec.language", "Idioma"},
        {"sec.compat_status", "Estado de compatibilidad"},
        {"status.active", "Activo"},
        {"status.inactive", "Inactivo"},
        {"status.enabled", "Activado"},
        {"status.disabled", "Desactivado"},
        {"status.ready", "Listo"},
        {"status.recording", "Grabando"},
        {"status.saved", "Guardado"},
        {"status.loading", "Cargando..."},
        {"status.error", "Error"},
        {"status.connected", "Conectado"},
        {"status.disconnected", "Desconectado"},
        {"status.no_tracks", "Aún no hay pistas analizadas"},
        {"status.compatible", "Compatible"},
        {"status.incompatible", "Incompatible"},
        {"dj.curve.warmup", "Calentamiento progresivo"},
        {"dj.curve.peak", "Clímax de club"},
        {"dj.curve.chill", "Descenso relajado"},
        {"dj.best_next", "Mejores pistas siguientes"},
        {"dj.avg_compat", "Compatibilidad media"},
        {"dj.avg_bpm_jump", "Salto medio de BPM"},
    });

    // 4. French (fr)
    register_pack("fr", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Studio Visuel, DSP Acoustique et DJ"},
        {"tab.all", "Tout"},
        {"tab.themes", "Thèmes"},
        {"tab.fx", "Effets"},
        {"tab.eq", "Égaliseur"},
        {"tab.bundles", "Packs"},
        {"tab.studio", "Studio"},
        {"tab.stats_social", "Stats et Social"},
        {"tab.dj_lab", "Labo DJ"},
        {"btn.enable", "Activer"},
        {"btn.disable", "Désactiver"},
        {"btn.reset", "Réinitialiser"},
        {"btn.apply", "Appliquer"},
        {"btn.save", "Enregistrer"},
        {"btn.refresh", "Actualiser"},
        {"btn.export", "Exporter"},
        {"btn.record", "Enregistrer"},
        {"btn.stop_rec", "Arrêter l'enregistrement"},
        {"btn.build_set", "Créer un set optimal"},
        {"btn.add_cue", "Ajouter un repère"},
        {"btn.clear", "Effacer"},
        {"sec.custom_themes", "Thèmes personnalisés"},
        {"sec.discord", "Discord Rich Presence"},
        {"sec.lastfm", "Scrobbling Last.fm"},
        {"sec.listening_stats", "Statistiques d'écoute"},
        {"sec.new_releases", "Radar des nouveautés"},
        {"sec.device_auto_eq", "Auto-EQ par périphérique"},
        {"sec.desktop_lyrics", "Paroles sur le bureau"},
        {"sec.visualizer", "Visualiseur audio"},
        {"sec.hotkeys_tray", "Raccourcis globaux et zone système"},
        {"sec.dj_set_builder", "Créateur de set DJ intelligent"},
        {"sec.cue_ab_loops", "Repères Cue et boucles A-B"},
        {"sec.mixtape_recorder", "Enregistreur de mixtape"},
        {"sec.language", "Langue"},
        {"sec.compat_status", "État de compatibilité"},
        {"status.active", "Actif"},
        {"status.inactive", "Inactif"},
        {"status.enabled", "Activé"},
        {"status.disabled", "Désactivé"},
        {"status.ready", "Prêt"},
        {"status.recording", "Enregistrement"},
        {"status.saved", "Enregistré"},
        {"status.loading", "Chargement..."},
        {"status.error", "Erreur"},
        {"status.connected", "Connecté"},
        {"status.disconnected", "Déconnecté"},
        {"status.no_tracks", "Aucune piste analysée"},
        {"status.compatible", "Compatible"},
        {"status.incompatible", "Incompatible"},
        {"dj.curve.warmup", "Montée progressive"},
        {"dj.curve.peak", "Pic club"},
        {"dj.curve.chill", "Descente chill"},
        {"dj.best_next", "Meilleurs titres suivants"},
        {"dj.avg_compat", "Compatibilité moyenne"},
        {"dj.avg_bpm_jump", "Saut BPM moyen"},
    });

    // 5. German (de)
    register_pack("de", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Visuelles, Akustik-DSP & DJ-Studio"},
        {"tab.all", "Alle"},
        {"tab.themes", "Designs"},
        {"tab.fx", "Effekte"},
        {"tab.eq", "Equalizer"},
        {"tab.bundles", "Pakete"},
        {"tab.studio", "Studio"},
        {"tab.stats_social", "Statistik & Social"},
        {"tab.dj_lab", "DJ-Labor"},
        {"btn.enable", "Aktivieren"},
        {"btn.disable", "Deaktivieren"},
        {"btn.reset", "Zurücksetzen"},
        {"btn.apply", "Anwenden"},
        {"btn.save", "Speichern"},
        {"btn.refresh", "Aktualisieren"},
        {"btn.export", "Exportieren"},
        {"btn.record", "Aufnehmen"},
        {"btn.stop_rec", "Aufnahme stoppen"},
        {"btn.build_set", "Optimales Set erstellen"},
        {"btn.add_cue", "Cue hinzufügen"},
        {"btn.clear", "Leeren"},
        {"sec.custom_themes", "Eigene Designs"},
        {"sec.discord", "Discord Rich Presence"},
        {"sec.lastfm", "Last.fm-Scrobbling"},
        {"sec.listening_stats", "Hörstatistiken"},
        {"sec.new_releases", "Neuerscheinungs-Radar"},
        {"sec.device_auto_eq", "Geräte-Auto-EQ"},
        {"sec.desktop_lyrics", "Desktop-Songtexte"},
        {"sec.visualizer", "Audio-Visualizer"},
        {"sec.hotkeys_tray", "Globale Tastenkürzel & Infobereich"},
        {"sec.dj_set_builder", "Smarter DJ-Set-Planer"},
        {"sec.cue_ab_loops", "Cue-Marker & A-B-Loops"},
        {"sec.mixtape_recorder", "Mixtape-Rekorder"},
        {"sec.language", "Sprache"},
        {"sec.compat_status", "Kompatibilitätsstatus"},
        {"status.active", "Aktiv"},
        {"status.inactive", "Inaktiv"},
        {"status.enabled", "Aktiviert"},
        {"status.disabled", "Deaktiviert"},
        {"status.ready", "Bereit"},
        {"status.recording", "Aufnahme läuft"},
        {"status.saved", "Gespeichert"},
        {"status.loading", "Wird geladen..."},
        {"status.error", "Fehler"},
        {"status.connected", "Verbunden"},
        {"status.disconnected", "Getrennt"},
        {"status.no_tracks", "Noch keine analysierten Titel"},
        {"status.compatible", "Kompatibel"},
        {"status.incompatible", "Inkompatibel"},
        {"dj.curve.warmup", "Warm-Up-Aufbau"},
        {"dj.curve.peak", "Peak-Time-Club"},
        {"dj.curve.chill", "Chill-Ausklang"},
        {"dj.best_next", "Beste nächste Titel"},
        {"dj.avg_compat", "Ø Kompatibilität"},
        {"dj.avg_bpm_jump", "Ø BPM-Sprung"},
    });

    // 6. Portuguese (pt)
    register_pack("pt", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Estúdio Visual, DSP Acústico e DJ"},
        {"tab.all", "Tudo"},
        {"tab.themes", "Temas"},
        {"tab.fx", "Efeitos"},
        {"tab.eq", "Equalizador"},
        {"tab.bundles", "Pacotes"},
        {"tab.studio", "Estúdio"},
        {"tab.stats_social", "Estatísticas e Social"},
        {"tab.dj_lab", "Lab DJ"},
        {"btn.enable", "Ativar"},
        {"btn.disable", "Desativar"},
        {"btn.reset", "Redefinir"},
        {"btn.apply", "Aplicar"},
        {"btn.save", "Salvar"},
        {"btn.refresh", "Atualizar"},
        {"btn.export", "Exportar"},
        {"btn.record", "Gravar"},
        {"btn.stop_rec", "Parar gravação"},
        {"btn.build_set", "Montar set ideal"},
        {"btn.add_cue", "Adicionar cue"},
        {"btn.clear", "Limpar"},
        {"sec.custom_themes", "Temas personalizados"},
        {"sec.discord", "Discord Rich Presence"},
        {"sec.lastfm", "Scrobbling do Last.fm"},
        {"sec.listening_stats", "Estatísticas de reprodução"},
        {"sec.new_releases", "Radar de lançamentos"},
        {"sec.device_auto_eq", "Auto-EQ por dispositivo"},
        {"sec.desktop_lyrics", "Letras na área de trabalho"},
        {"sec.visualizer", "Visualizador de áudio"},
        {"sec.hotkeys_tray", "Atalhos globais e bandeja"},
        {"sec.dj_set_builder", "Construtor inteligente de sets DJ"},
        {"sec.cue_ab_loops", "Marcadores Cue e loops A-B"},
        {"sec.mixtape_recorder", "Gravador de mixtape"},
        {"sec.language", "Idioma"},
        {"sec.compat_status", "Status de compatibilidade"},
        {"status.active", "Ativo"},
        {"status.inactive", "Inativo"},
        {"status.enabled", "Ativado"},
        {"status.disabled", "Desativado"},
        {"status.ready", "Pronto"},
        {"status.recording", "Gravando"},
        {"status.saved", "Salvo"},
        {"status.loading", "Carregando..."},
        {"status.error", "Erro"},
        {"status.connected", "Conectado"},
        {"status.disconnected", "Desconectado"},
        {"status.no_tracks", "Nenhuma faixa analisada ainda"},
        {"status.compatible", "Compatível"},
        {"status.incompatible", "Incompatível"},
        {"dj.curve.warmup", "Aquecimento progressivo"},
        {"dj.curve.peak", "Pico de pista"},
        {"dj.curve.chill", "Encerramento chill"},
        {"dj.best_next", "Melhores próximas faixas"},
        {"dj.avg_compat", "Compatibilidade média"},
        {"dj.avg_bpm_jump", "Salto médio de BPM"},
    });

    // 7. Italian (it)
    register_pack("it", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Studio Visivo, DSP Acustico e DJ"},
        {"tab.all", "Tutto"},
        {"tab.themes", "Temi"},
        {"tab.fx", "Effetti"},
        {"tab.eq", "Equalizzatore"},
        {"tab.bundles", "Pacchetti"},
        {"tab.studio", "Studio"},
        {"tab.stats_social", "Statistiche e Social"},
        {"tab.dj_lab", "DJ Lab"},
        {"btn.enable", "Attiva"},
        {"btn.disable", "Disattiva"},
        {"btn.reset", "Ripristina"},
        {"btn.apply", "Applica"},
        {"btn.save", "Salva"},
        {"btn.refresh", "Aggiorna"},
        {"btn.export", "Esporta"},
        {"btn.record", "Registra"},
        {"btn.stop_rec", "Ferma registrazione"},
        {"btn.build_set", "Crea set ottimale"},
        {"btn.add_cue", "Aggiungi cue"},
        {"btn.clear", "Pulisci"},
        {"sec.custom_themes", "Temi personalizzati"},
        {"sec.discord", "Discord Rich Presence"},
        {"sec.lastfm", "Scrobbling Last.fm"},
        {"sec.listening_stats", "Statistiche di ascolto"},
        {"sec.new_releases", "Radar nuove uscite"},
        {"sec.device_auto_eq", "Auto-EQ per dispositivo"},
        {"sec.desktop_lyrics", "Testi sul desktop"},
        {"sec.visualizer", "Visualizzatore audio"},
        {"sec.hotkeys_tray", "Scorciatoie globali e tray"},
        {"sec.dj_set_builder", "Creatore intelligente di set DJ"},
        {"sec.cue_ab_loops", "Marcatori Cue e loop A-B"},
        {"sec.mixtape_recorder", "Registratore mixtape"},
        {"sec.language", "Lingua"},
        {"sec.compat_status", "Stato di compatibilità"},
        {"status.active", "Attivo"},
        {"status.inactive", "Inattivo"},
        {"status.enabled", "Attivato"},
        {"status.disabled", "Disattivato"},
        {"status.ready", "Pronto"},
        {"status.recording", "In registrazione"},
        {"status.saved", "Salvato"},
        {"status.loading", "Caricamento..."},
        {"status.error", "Errore"},
        {"status.connected", "Connesso"},
        {"status.disconnected", "Disconnesso"},
        {"status.no_tracks", "Nessuna traccia analizzata"},
        {"status.compatible", "Compatibile"},
        {"status.incompatible", "Incompatibile"},
        {"dj.curve.warmup", "Riscaldamento progressivo"},
        {"dj.curve.peak", "Picco da club"},
        {"dj.curve.chill", "Chiusura chill"},
        {"dj.best_next", "Migliori tracce successive"},
        {"dj.avg_compat", "Compatibilità media"},
        {"dj.avg_bpm_jump", "Salto BPM medio"},
    });

    // 8. Russian (ru)
    register_pack("ru", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "Визуальная, акустическая DSP и DJ-студия"},
        {"tab.all", "Все"},
        {"tab.themes", "Темы"},
        {"tab.fx", "Эффекты"},
        {"tab.eq", "Эквалайзер"},
        {"tab.bundles", "Наборы"},
        {"tab.studio", "Студия"},
        {"tab.stats_social", "Статистика и соцсети"},
        {"tab.dj_lab", "DJ-лаборатория"},
        {"btn.enable", "Включить"},
        {"btn.disable", "Отключить"},
        {"btn.reset", "Сбросить"},
        {"btn.apply", "Применить"},
        {"btn.save", "Сохранить"},
        {"btn.refresh", "Обновить"},
        {"btn.export", "Экспорт"},
        {"btn.record", "Запись"},
        {"btn.stop_rec", "Остановить запись"},
        {"btn.build_set", "Собрать оптимальный сет"},
        {"btn.add_cue", "Добавить метку"},
        {"btn.clear", "Очистить"},
        {"sec.custom_themes", "Пользовательские темы"},
        {"sec.discord", "Статус Discord"},
        {"sec.lastfm", "Скробблинг Last.fm"},
        {"sec.listening_stats", "Статистика прослушиваний"},
        {"sec.new_releases", "Радар новинок"},
        {"sec.device_auto_eq", "Авто-EQ для устройств"},
        {"sec.desktop_lyrics", "Текст песен на рабочем столе"},
        {"sec.visualizer", "Аудиовизуализатор"},
        {"sec.hotkeys_tray", "Горячие клавиши и трей"},
        {"sec.dj_set_builder", "Умный конструктор DJ-сетов"},
        {"sec.cue_ab_loops", "Метки Cue и петли A-B"},
        {"sec.mixtape_recorder", "Запись микстейпа"},
        {"sec.language", "Язык"},
        {"sec.compat_status", "Статус совместимости"},
        {"status.active", "Активно"},
        {"status.inactive", "Неактивно"},
        {"status.enabled", "Включено"},
        {"status.disabled", "Отключено"},
        {"status.ready", "Готово"},
        {"status.recording", "Идёт запись"},
        {"status.saved", "Сохранено"},
        {"status.loading", "Загрузка..."},
        {"status.error", "Ошибка"},
        {"status.connected", "Подключено"},
        {"status.disconnected", "Отключено"},
        {"status.no_tracks", "Пока нет проанализированных треков"},
        {"status.compatible", "Совместимо"},
        {"status.incompatible", "Несовместимо"},
        {"dj.curve.warmup", "Плавный разогрев"},
        {"dj.curve.peak", "Пик клубного сета"},
        {"dj.curve.chill", "Спокойное завершение"},
        {"dj.best_next", "Лучшие следующие треки"},
        {"dj.avg_compat", "Средняя совместимость"},
        {"dj.avg_bpm_jump", "Средний скачок BPM"},
    });

    // 9. Japanese (ja)
    register_pack("ja", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "ビジュアル・音響DSP & DJスタジオ"},
        {"tab.all", "すべて"},
        {"tab.themes", "テーマ"},
        {"tab.fx", "エフェクト"},
        {"tab.eq", "イコライザー"},
        {"tab.bundles", "バンドル"},
        {"tab.studio", "スタジオ"},
        {"tab.stats_social", "統計・ソーシャル"},
        {"tab.dj_lab", "DJラボ"},
        {"btn.enable", "有効にする"},
        {"btn.disable", "無効にする"},
        {"btn.reset", "リセット"},
        {"btn.apply", "適用"},
        {"btn.save", "保存"},
        {"btn.refresh", "更新"},
        {"btn.export", "書き出し"},
        {"btn.record", "録音"},
        {"btn.stop_rec", "録音停止"},
        {"btn.build_set", "最適セットを構築"},
        {"btn.add_cue", "キュー追加"},
        {"btn.clear", "クリア"},
        {"sec.custom_themes", "カスタムテーマ"},
        {"sec.discord", "Discord リッチプレゼンス"},
        {"sec.lastfm", "Last.fm スクロブル"},
        {"sec.listening_stats", "リスニング統計"},
        {"sec.new_releases", "新譜レーダー"},
        {"sec.device_auto_eq", "デバイス別オートEQ"},
        {"sec.desktop_lyrics", "デスクトップ歌詞オーバーレイ"},
        {"sec.visualizer", "オーディオビジュアライザー"},
        {"sec.hotkeys_tray", "グローバルホットキーとトレイ"},
        {"sec.dj_set_builder", "スマートDJセットビルダー"},
        {"sec.cue_ab_loops", "キューマーカーとA-Bループ"},
        {"sec.mixtape_recorder", "ミックステープ録音"},
        {"sec.language", "言語"},
        {"sec.compat_status", "互換性ステータス"},
        {"status.active", "アクティブ"},
        {"status.inactive", "非アクティブ"},
        {"status.enabled", "有効"},
        {"status.disabled", "無効"},
        {"status.ready", "準備完了"},
        {"status.recording", "録音中"},
        {"status.saved", "保存済み"},
        {"status.loading", "読み込み中..."},
        {"status.error", "エラー"},
        {"status.connected", "接続済み"},
        {"status.disconnected", "未接続"},
        {"status.no_tracks", "解析済みトラックはまだありません"},
        {"status.compatible", "互換あり"},
        {"status.incompatible", "非互換"},
        {"dj.curve.warmup", "ウォームアップ上昇"},
        {"dj.curve.peak", "ピークタイムクラブ"},
        {"dj.curve.chill", "チル・クールダウン"},
        {"dj.best_next", "おすすめの次の曲"},
        {"dj.avg_compat", "平均相性スコア"},
        {"dj.avg_bpm_jump", "平均BPM差"},
    });

    // 10. Korean (ko)
    register_pack("ko", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "비주얼, 어쿠스틱 DSP 및 DJ 스튜디오"},
        {"tab.all", "전체"},
        {"tab.themes", "테마"},
        {"tab.fx", "이펙트"},
        {"tab.eq", "이퀄라이저"},
        {"tab.bundles", "번들"},
        {"tab.studio", "스튜디오"},
        {"tab.stats_social", "통계 및 소셜"},
        {"tab.dj_lab", "DJ 랩"},
        {"btn.enable", "활성화"},
        {"btn.disable", "비활성화"},
        {"btn.reset", "초기화"},
        {"btn.apply", "적용"},
        {"btn.save", "저장"},
        {"btn.refresh", "새로고침"},
        {"btn.export", "내보내기"},
        {"btn.record", "녹음"},
        {"btn.stop_rec", "녹음 중지"},
        {"btn.build_set", "최적 세트 구성"},
        {"btn.add_cue", "큐 추가"},
        {"btn.clear", "지우기"},
        {"sec.custom_themes", "사용자 지정 테마"},
        {"sec.discord", "Discord 리치 프레즌스"},
        {"sec.lastfm", "Last.fm 스크로블링"},
        {"sec.listening_stats", "청취 통계"},
        {"sec.new_releases", "신곡 레이더"},
        {"sec.device_auto_eq", "장치별 자동 EQ"},
        {"sec.desktop_lyrics", "데스크톱 가사 오버레이"},
        {"sec.visualizer", "오디오 비주얼라이저"},
        {"sec.hotkeys_tray", "전역 단축키 및 시스템 트레이"},
        {"sec.dj_set_builder", "스마트 DJ 세트 빌더"},
        {"sec.cue_ab_loops", "큐 마커 및 A-B 루프"},
        {"sec.mixtape_recorder", "믹스테이프 레코더"},
        {"sec.language", "언어"},
        {"sec.compat_status", "호환성 상태"},
        {"status.active", "활성"},
        {"status.inactive", "비활성"},
        {"status.enabled", "사용 중"},
        {"status.disabled", "사용 안 함"},
        {"status.ready", "준비됨"},
        {"status.recording", "녹음 중"},
        {"status.saved", "저장됨"},
        {"status.loading", "불러오는 중..."},
        {"status.error", "오류"},
        {"status.connected", "연결됨"},
        {"status.disconnected", "연결 끊김"},
        {"status.no_tracks", "분석된 트랙이 아직 없습니다"},
        {"status.compatible", "호환됨"},
        {"status.incompatible", "호환되지 않음"},
        {"dj.curve.warmup", "워밍업 빌드업"},
        {"dj.curve.peak", "피크타임 클럽"},
        {"dj.curve.chill", "칠 와인드다운"},
        {"dj.best_next", "추천 다음 트랙"},
        {"dj.avg_compat", "평균 호환성"},
        {"dj.avg_bpm_jump", "평균 BPM 변화"},
    });

    // 11. Simplified Chinese (zh-CN)
    register_pack("zh-CN", {
        {"app.title", "Better Apple Music"},
        {"app.subtitle", "视觉、声学 DSP 与 DJ 工作室"},
        {"tab.all", "全部"},
        {"tab.themes", "主题"},
        {"tab.fx", "音效"},
        {"tab.eq", "均衡器"},
        {"tab.bundles", "组合包"},
        {"tab.studio", "工作室"},
        {"tab.stats_social", "统计与社交"},
        {"tab.dj_lab", "DJ 实验室"},
        {"btn.enable", "启用"},
        {"btn.disable", "禁用"},
        {"btn.reset", "重置"},
        {"btn.apply", "应用"},
        {"btn.save", "保存"},
        {"btn.refresh", "刷新"},
        {"btn.export", "导出"},
        {"btn.record", "录制"},
        {"btn.stop_rec", "停止录制"},
        {"btn.build_set", "生成最佳歌单"},
        {"btn.add_cue", "添加提示点"},
        {"btn.clear", "清空"},
        {"sec.custom_themes", "自定义主题"},
        {"sec.discord", "Discord 状态显示"},
        {"sec.lastfm", "Last.fm 听歌记录"},
        {"sec.listening_stats", "听歌统计"},
        {"sec.new_releases", "新歌发布雷达"},
        {"sec.device_auto_eq", "分设备自动均衡器"},
        {"sec.desktop_lyrics", "桌面悬浮歌词"},
        {"sec.visualizer", "音频可视化"},
        {"sec.hotkeys_tray", "全局快捷键与系统托盘"},
        {"sec.dj_set_builder", "智能 DJ 歌单编排器"},
        {"sec.cue_ab_loops", "Cue 标记与 A-B 循环"},
        {"sec.mixtape_recorder", "混音带录制器"},
        {"sec.language", "语言"},
        {"sec.compat_status", "兼容性状态"},
        {"status.active", "已激活"},
        {"status.inactive", "未激活"},
        {"status.enabled", "已启用"},
        {"status.disabled", "已禁用"},
        {"status.ready", "就绪"},
        {"status.recording", "正在录制"},
        {"status.saved", "已保存"},
        {"status.loading", "正在加载..."},
        {"status.error", "错误"},
        {"status.connected", "已连接"},
        {"status.disconnected", "未连接"},
        {"status.no_tracks", "暂无已分析曲目"},
        {"status.compatible", "兼容"},
        {"status.incompatible", "不兼容"},
        {"dj.curve.warmup", "渐进热场"},
        {"dj.curve.peak", "派对高潮"},
        {"dj.curve.chill", "舒缓收尾"},
        {"dj.best_next", "最佳下一首推荐"},
        {"dj.avg_compat", "平均匹配度"},
        {"dj.avg_bpm_jump", "平均 BPM 跨度"},
    });
}

std::string LocalizationManager::resolve_language_code_locked(std::string_view code) const {
    const std::string norm = normalize_lang_tag(code);
    if (norm.empty()) {
        return {};
    }

    // 1) Exact case-insensitive match (with '_' normalized to '-').
    for (const auto& info : languages_) {
        if (normalize_lang_tag(info.code) == norm) {
            return info.code;
        }
    }

    // 2) Primary language subtag match (e.g. "en-US" -> "en", "pt-BR" -> "pt", "zh" -> "zh-CN").
    const std::size_t dash = norm.find('-');
    const std::string primary = (dash == std::string::npos) ? norm : norm.substr(0u, dash);
    for (const auto& info : languages_) {
        const std::string info_norm = normalize_lang_tag(info.code);
        const std::size_t info_dash = info_norm.find('-');
        const std::string info_primary =
            (info_dash == std::string::npos) ? info_norm : info_norm.substr(0u, info_dash);
        if (info_primary == primary) {
            return info.code;
        }
    }

    return {};
}

std::vector<LanguageInfo> LocalizationManager::available_languages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return languages_;
}

bool LocalizationManager::set_language(std::string_view code) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string resolved = resolve_language_code_locked(code);
    if (resolved.empty()) {
        return false;
    }
    current_code_ = resolved;
    return true;
}

std::string LocalizationManager::current_language() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_code_;
}

bool LocalizationManager::is_rtl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& info : languages_) {
        if (info.code == current_code_) {
            return info.rtl;
        }
    }
    return false;
}

void LocalizationManager::clear_user_overrides() {
    std::lock_guard<std::mutex> lock(mutex_);
    overrides_.clear();
}

void LocalizationManager::load_user_overrides_from_dir(const std::filesystem::path& locales_dir) {
    if (locales_dir.empty()) {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(locales_dir, ec) || !std::filesystem::is_directory(locales_dir, ec)) {
        return;
    }

    std::vector<std::pair<std::string, StringTable>> loaded_packs;
    for (const auto& entry : std::filesystem::directory_iterator(locales_dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec)) {
            continue;
        }
        const std::filesystem::path file_path = entry.path();
        if (normalize_lang_tag(file_path.extension().string()) != ".json") {
            continue;
        }

        std::ifstream ifs(file_path, std::ios::binary);
        if (!ifs.is_open()) {
            continue;
        }
        std::ostringstream oss;
        oss << ifs.rdbuf();
        if (ifs.bad()) {
            continue;
        }

        const std::string body = strip_utf8_bom(oss.str());
        const json parsed = json::parse(body.begin(), body.end(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            continue;
        }

        const json* source_obj = &parsed;
        const auto strings_it = parsed.find("strings");
        if (strings_it != parsed.end() && strings_it->is_object()) {
            source_obj = &(*strings_it);
        }

        StringTable pack;
        for (auto it = source_obj->begin(); it != source_obj->end(); ++it) {
            if (it.value().is_string()) {
                pack[it.key()] = it.value().get<std::string>();
            }
        }
        if (!pack.empty()) {
            loaded_packs.emplace_back(file_path.stem().string(), std::move(pack));
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [stem, pack] : loaded_packs) {
        const std::string resolved = resolve_language_code_locked(stem);
        if (resolved.empty()) {
            continue;
        }
        StringTable& dest = overrides_[resolved];
        for (auto& [k, v] : pack) {
            dest[k] = std::move(v);
        }
    }
}

std::string LocalizationManager::tr(std::string_view key, std::string_view fallback_en) const {
    if (key.empty()) {
        return std::string(fallback_en);
    }

    std::lock_guard<std::mutex> lock(mutex_);

    auto lookup = [&](const std::map<std::string, StringTable, std::less<>>& catalog,
                      const std::string& lang) -> const std::string* {
        const auto lang_it = catalog.find(lang);
        if (lang_it == catalog.end()) {
            return nullptr;
        }
        const auto str_it = lang_it->second.find(key);
        if (str_it == lang_it->second.end() || str_it->second.empty()) {
            return nullptr;
        }
        return &str_it->second;
    };

    if (const std::string* val = lookup(overrides_, current_code_); val != nullptr) {
        return *val;
    }
    if (const std::string* val = lookup(builtin_, current_code_); val != nullptr) {
        return *val;
    }
    if (current_code_ != "en") {
        if (const std::string* val = lookup(overrides_, "en"); val != nullptr) {
            return *val;
        }
        if (const std::string* val = lookup(builtin_, "en"); val != nullptr) {
            return *val;
        }
    }
    if (!fallback_en.empty()) {
        return std::string(fallback_en);
    }
    return std::string(key);
}

} // namespace betteram::core
