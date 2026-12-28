"""Launcher copy. Build logs retain their original diagnostics."""

import ctypes


def display_language(choice: str) -> str:
    if choice in ("en", "de"):
        return choice
    try:
        # Primary LANGID 0x07 covers all regional variants of German.
        if ctypes.windll.kernel32.GetUserDefaultUILanguage() & 0x3ff == 7:
            return "de"
    except (AttributeError, OSError):
        pass
    return "en"


class Text:
    def __init__(self, choice="auto"):
        self.english = display_language(choice) == "en"

    def __call__(self, key, **values):
        return STRINGS[key][0 if self.english else 1].format(**values)


STRINGS = {
    "display": ("Display", "Anzeige"),
    "display_title": ("Frame rate & display", "Bildrate und Anzeige"),
    "display_next": ("Changes apply on the next game start.", "Änderungen gelten ab dem nächsten Spielstart."),
    "display_target": ("Target frame rate", "Zielbildrate"),
    "original": ("Original · 50 FPS", "Original · 50 FPS"),
    "fg_off": ("Original PAL timing without generated frames.", "Originales PAL-Tempo ohne Zwischenbilder."),
    "fg_on": ("Experimental · Motion is estimated between frames. Fast turns can cause artifacts and slight input delay.",
              "Experimentell · Zwischenbilder können bei schnellen Drehungen Bildfehler und eine leichte Eingabeverzögerung verursachen."),
    "background_controller": ("Allow controller input while the game is in the background",
                              "Controller auch im Hintergrund verwenden"),
    "vsync_hint": ("Sync to the display to reduce tearing. Your refresh rate may limit FPS.",
                   "Synchronisiert die Ausgabe mit dem Monitor. Seine Bildwiederholrate kann die FPS begrenzen."),
    "show_stats": ("Show FPS and game speed", "FPS und Spieltempo anzeigen"),
    "stats_hint": ("Toggle with F10 or in the Esc menu. FPS includes generated frames. 100% means full PAL speed.",
                   "Mit F10 oder im Esc-Menü umschalten. FPS zählt Zwischenbilder mit. 100 % entspricht vollem PAL-Tempo."),
    "build_test": ("BUILD TEST", "BAUZEIT-TEST"),
    "region": ("EUROPE    •    PAL    /    SCES-53642", "EUROPA    •    PAL    /    SCES-53642"),
    "test_title": ("Ape Escape 3 PC – Build test", "Ape Escape 3 PC – Bauzeit-Test"),
    "window_title": ("Ape Escape 3 PC – Early Preview {version}", "Ape Escape 3 PC – Vorschau {version}"),
    "preview": ("EARLY PREVIEW    /    {version}", "VORSCHAU    /    {version}"),
    "bug": ("Report issue", "Fehler melden"),
    "direct_play": ("Skip the launcher after setup", "Nach der Einrichtung direkt ins Spiel starten"),
    "direct_hint": (
        "Hold Shift at startup to show the launcher. You can also open it from the in-game pause menu.",
        "Halte beim Start die Umschalttaste gedrückt, um den Launcher zu öffnen. Im Spiel geht das über das Pausenmenü.",
    ),
    "game_active": ("Game settings", "Spieleinstellungen"),
    "next_resolution": ("Resolution on next start", "Auflösung beim nächsten Start"),
    "hide": ("Back to game", "Zurück zum Spiel"),
    "guide": ("Guide", "Anleitung"),
    "readonly": (
        "This folder is read-only. Extract the package to a writable folder such as C:\\Games\\AE3, then restart.",
        "Dieser Ordner ist schreibgeschützt. Bitte entpacke das Paket in einen normalen Ordner (zum Beispiel C:\\Spiele\\AE3), nicht nach Programme, und starte neu.",
    ),
    "long_path": (
        "This path is too long ({length} characters, maximum {limit}). Extract to a shorter path such as C:\\Games\\AE3, then restart.",
        "Der Ordnerpfad ist zu lang ({length} Zeichen, höchstens {limit}). Der Bau würde mittendrin an zu langen Dateipfaden scheitern. Bitte entpacke das Paket in einen kurzen Ordner (zum Beispiel C:\\Spiele\\AE3) und starte dort neu.",
    ),
    "open_failed": ("Could not open", "Öffnen fehlgeschlagen"),
    "folder": ("Choose another folder", "Anderen Ordner verwenden"),
    "package_mismatch": (
        "Set up this preview in a new folder. Use the guide to carry over your memory card.",
        "Richte diese Vorschau in einem neuen Ordner ein. Übernimm deine Speicherkarte nach der Anleitung.",
    ),
    "close": ("Close", "Schließen"),
    "ready": ("Ready to play", "Das Spiel ist bereit."),
    "resolution": ("Internal resolution", "Interne Auflösung"),
    "experimental": ("⚠  {scale}× is highly experimental", "⚠  {scale}× ist sehr experimentell"),
    "slow": (
        "The game may stutter or run in slow motion. Switch back to 1× if this happens.",
        "Das Spiel kann stark ruckeln oder langsamer laufen. Wechsle dann zurück auf 1×.",
    ),
    "native": (
        "1× is recommended for smooth gameplay.",
        "1× ist die empfohlene Auflösung für flüssiges Spielen.",
    ),
    "play": ("▶   Play", "▶   Spielen"),
    "controls": ("Controls", "Steuerung"),
    "setup": ("Set up the game", "Spiel einrichten"),
    "continue_setup": ("Continue setup", "Einrichtung fortsetzen"),
    "resume_text": (
        "Continue with the same ISO or choose another disc image.",
        "Du kannst mit derselben ISO weitermachen oder eine neue auswählen.",
    ),
    "update_save": (
        "The update rebuilds the game from your ISO. Your previous installation and memory card are kept as a backup.",
        "Das Update baut das Spiel aus deiner ISO neu. Die bisherige Installation samt Speicherkarte bleibt als Sicherung erhalten.",
    ),
    "iso_hint": (
        "Select an ISO of your European disc. It is read locally on your PC.",
        "Wähle die ISO deiner europäischen Disc. Sie wird nur auf deinem PC gelesen.",
    ),
    "space_required": (
        "Setup • x64 CPU with AVX2 • 12 GB in addition to the ISO",
        "Einrichtung • x64-CPU mit AVX2 • 12 GB zusätzlich zur ISO",
    ),
    "avx2_required": (
        "Windows reports that AVX2 is unavailable. This version requires an x64 CPU with AVX2. Installing build tools or choosing another ISO won't fix this.",
        "Laut Windows ist AVX2 nicht verfügbar. Diese Version benötigt eine x64-CPU mit AVX2. Andere Build-Tools oder eine andere ISO helfen hier nicht.",
    ),
    "build_time": (
        "Allow about 20–60 minutes, possibly longer on some PCs. Setup can help install missing Build Tools and Git after the initial check.",
        "Plane etwa 20–60 Minuten ein, je nach PC auch länger. Fehlende Build Tools und Git kannst du nach der Prüfung installieren.",
    ),
    "low_space": (
        "Only {gb} GB free. Free up some space before starting.",
        "Nur {gb} GB frei. Bitte schaffe vor dem Start mehr Platz.",
    ),
    "free": ("{gb} GB free on the destination drive", "{gb} GB frei auf dem Ziellaufwerk"),
    "resume": ("Resume build", "Bau fortsetzen"),
    "retry_setup": ("Try again", "Erneut versuchen"),
    "setup_locked": (
        "Windows blocked access to setup files. Close other apps using this folder, then try again.",
        "Windows hat den Zugriff auf die Einrichtungsdateien gesperrt. Schließe andere Programme, "
        "die diesen Ordner verwenden, und versuche es erneut.",
    ),
    "another": ("Choose another ISO", "Andere ISO auswählen"),
    "select": ("Choose ISO…", "ISO auswählen…"),
    "no_guide": ("Guide unavailable", "Anleitung nicht verfügbar"),

    "arrows": ("Arrow keys", "Pfeiltasten"),
    "dpad": ("D-pad", "Steuerkreuz"),
    "sticks": ("Left / right stick", "Linker / rechter Stick"),
    "cross": ("Cross / Circle", "Kreuz / Kreis"),
    "jump": ("Jump (R1)", "Springen (R1)"),
    "space": ("X or Space  /  C", "X oder Leertaste  /  C"),
    "pause": ("Pause and display", "Pause und Anzeige"),
    "scale_error": ("Resolution not saved", "Auflösung nicht gespeichert"),
    "setting_error": (
        "Could not save your setting.\n\n{exc}",
        "Die Einstellung konnte nicht gespeichert werden.\n\n{exc}",
    ),
    "choose": ("Choose a disc image of SCES-53642", "ISO-Abbild von SCES-53642 auswählen"),
    "iso_files": ("ISO images", "ISO-Abbilder"),
    "resume_question": ("Resume build?", "Bau fortsetzen?"),
    "resume_choices": (
        "This ISO has an existing build.\n\nYes to resume, No to start over, or Cancel to go back.",
        "Für dieses ISO-Abbild ist ein Bau gespeichert.\n\nJa: fortsetzen. Nein: neu bauen. Abbrechen: zurück.",
    ),
    "load": ("Installation performance", "Leistung bei der Installation"),
    "speed": ("How much of your PC should setup use?", "Wie viel Leistung darf die Installation nutzen?"),
    "recommended": ("  ·  Recommended", "  ·  Empfohlen"),
    "cores": (
        "Detected {cpus} logical cores. Up to {job_limit} jobs based on CPU and available RAM.",
        "Erkannt: {cpus} logische Kerne. Obergrenze: {job_limit} Läufe (CPU und Arbeitsspeicher).",
    ),
    "start_build": ("Start build", "Bau starten"),
    "back": ("Back", "Zurück"),
    "build_load": (
        "Building the game can temporarily slow down your PC.",
        "Während des Baus kann dein PC langsamer reagieren.",
    ),
    "cancel": ("Cancel", "Abbrechen"),
    "log": ("Log (last 500 lines)", "Protokoll (letzte 500 Zeilen)"),
    "checking": ("Checking disc and build tools …", "Disc und Entwicklungswerkzeuge werden geprüft …"),
    "local": ("Choose an ISO on a local drive.", "Bitte wähle ein ISO-Abbild auf einem lokalen Laufwerk."),
    "network": (
        "Please copy the ISO to a local drive first.",
        "Bitte wähle kein ISO-Abbild auf einem Netzlaufwerk.",
    ),
    "missing_iso": (
        "ISO not found. Please select it again.",
        "Das ISO-Abbild wurde nicht gefunden. Bitte wähle es erneut.",
    ),
    "unknown": ("• No details available", "• Keine Einzelheiten verfügbar"),
    "incomplete": (
        "Some build tools are still missing after installation.",
        "Die Entwicklungswerkzeuge sind nach der Installation weiterhin unvollständig.",
    ),
    "refused": ("Installation was not confirmed.", "Die Installation wurde nicht bestätigt."),
    "msvc": (
        "Microsoft Build Tools (several GB from Microsoft)",
        "die Microsoft Build Tools (mehrere GB, Quelle: Microsoft)",
    ),
    "git": ("Git for Windows (from git-scm via WinGet)", "Git für Windows (Quelle: git-scm über winget)"),
    "missing_tools": ("Build tools required", "Entwicklungswerkzeuge fehlen"),
    "install_question": (
        "Missing components\n{items}\n\nInstall {wanted} now?",
        "Es fehlen:\n{items}\n\nSollen jetzt {wanted} installiert werden?",
    ),
    "need": (
        "These tools are required for setup. Choose your ISO to try again.",
        "Die Installation benötigt diese Werkzeuge. Wähle die ISO für einen neuen Versuch aus.",
    ),
    "installing": ("Installing build tools …", "Entwicklungswerkzeuge werden installiert …"),
    "state_error": (
        "Could not save build progress.\n\n{exc}",
        "Der Bauzustand konnte nicht gespeichert werden.\n\n{exc}",
    ),
    "starting": ("Starting build …", "Bau wird gestartet …"),
    "resuming": ("Resuming build …", "Bau wird fortgesetzt …"),
    "cancelling": ("Cancelling build …", "Bau wird abgebrochen …"),
    "ee_configure": ("Preparing the compiler", "Compiler vorbereiten"),
    "ee_inputs": ("Checking source files", "Quelldateien prüfen"),
    "ee_previous": ("Checking the previous build", "Vorherigen Bau prüfen"),
    "ee_copy": ("Copying reusable files", "Wiederverwendbare Dateien kopieren"),
    "ee_verify_copy": ("Checking copied files", "Kopierte Dateien prüfen"),
    "ee_build": ("Checking what needs to be built", "Spielcode auf Änderungen prüfen"),
    "ee_hot": ("Optimizing game code", "Spielcode optimieren"),
    "ee_compiling": ("Building game code", "Spielcode kompilieren"),
    "ee_reused": ("Game code is up to date", "Spielcode ist aktuell"),
    "reused_detail": ("Reused the compiled game code. No full rebuild needed.",
                      "Kompilierter Spielcode übernommen. Ein kompletter Neubau entfällt."),
    "ee_finish": ("Checking compiler output", "Compilerergebnis prüfen"),
    "ee_seal": ("Verifying files for future updates", "Dateien für Updates prüfen"),
    "step": ("Step {k} of {n}", "Schritt {k} von {n}"),
    "cancelled": (
        "Build cancelled. You can resume it later.",
        "Der Bau wurde abgebrochen. Du kannst ihn später fortsetzen.",
    ),
    "build_access": (
        "{phase}\nWindows blocked file access (error {winerror}).\n\n"
        "Close other apps using the installation folder and choose “Resume build”. "
        "If it happens again, check your write permissions for that folder.\nDetails in local/launcher-build.log",
        "{phase}\nWindows hat den Dateizugriff verweigert (Fehler {winerror}).\n\n"
        "Schließe andere Programme, die den Installationsordner verwenden, und wähle „Bau fortsetzen“. "
        "Falls der Fehler erneut auftritt, prüfe deine Schreibrechte für diesen Ordner.\nDetails in local/launcher-build.log",
    ),
    "build_space": (
        "{phase}\nThe drive is full. Free up space and choose “Resume build”.",
        "{phase}\nDas Laufwerk ist voll. Schaffe Platz und wähle „Bau fortsetzen“.",
    ),
    "build_path": (
        "{phase}\nThe file path is too long. Use a shorter installation path.",
        "{phase}\nDer Dateipfad ist zu lang. Wähle einen kürzeren Installationspfad.",
    ),
    "build_failed": (
        "{phase}\nBuild stopped (code {code}). Choose “Resume build” to retry. "
        "If it stops again, include local/launcher-build.log in your bug report.",
        "{phase}\nDer Bau wurde unterbrochen (Code {code}). Wähle „Bau fortsetzen“. "
        "Falls der Bau erneut stoppt, füge deinem Fehlerbericht local/launcher-build.log bei.",
    ),
    "preparing": ("Setting up the game …", "Das Spiel wird eingerichtet …"),
    "almost": (
        "Build complete. Waiting for setup to finish.",
        "Der Bau ist abgeschlossen. Bitte warte auf die Einrichtung.",
    ),
    "code": ("Error code {code}.", "Fehlercode: {code}."),
    "no_game": ("Game package not found.", "Das Spielpaket wurde nicht gefunden."),
    "saved_card_found": (
        "A previous update left a save in local/game.before-…. Close both launchers. Copy the slot0.ps2 "
        "you want from its profile folder into local/game/profile, creating the folders if needed. "
        "Keep the original. For a fresh start, install in a separate empty folder.",
        "Ein früheres Update hat einen Spielstand in local/game.before-… hinterlassen. Schließe beide Launcher. "
        "Kopiere die gewünschte slot0.ps2 aus dem zugehörigen Unterordner profile nach local/game/profile. "
        "Lege die Ordner bei Bedarf an und behalte das Original. Für einen Neustart nutze einen separaten leeren Ordner.",
    ),
    "setup_failed": (
        "Setup failed. {reason}\nSee local/launcher-build.log for details.",
        "Die Einrichtung ist fehlgeschlagen. {reason}\nEinzelheiten stehen in local/launcher-build.log.",
    ),
    "reset_error": (
        "Ready to play. Saved build progress could not be cleared.",
        "Das Spiel ist bereit. Der gespeicherte Bauzustand konnte aber nicht zurückgesetzt werden.",
    ),
    "running": ("Starting or running the game …", "Das Spiel läuft oder wird gestartet …"),
    "game_busy_title": ("Another session is active", "Eine andere Sitzung läuft"),
    "game_busy": (
        "A game or test session is already running. Choose Play again once it has ended.",
        "Ein Spiel- oder Testlauf ist bereits aktiv. Klicke erneut auf Spielen, sobald er beendet ist.",
    ),
    "copy_error": ("Copy report", "Bericht kopieren"),
    "open_issue": ("Open GitHub issue", "GitHub-Issue öffnen"),
    "report_hint": (
        "Only the English report is copied. Nothing is sent automatically.",
        "Kopiert nur den englischen Bericht. Es wird nichts automatisch gesendet.",
    ),
    "error_copied": (
        "Copied. Paste into GitHub and describe what happened.",
        "Kopiert. Auf GitHub einfügen und kurz beschreiben, was passiert ist.",
    ),
    "copy_failed": (
        "Clipboard unavailable. Try copying again.",
        "Zwischenablage nicht verfügbar. Bitte erneut versuchen.",
    ),
    "crashed": ("Game error", "Spielfehler"),
    "exited": (
        "The game stopped with an error (code {code}).\nIssue report",
        "Das Spiel wurde mit einem Fehler beendet (Code {code}).\nFehlerbericht auf Englisch",
    ),
    "local_log": ("Show local log (may contain personal paths)", "Lokales Protokoll anzeigen (kann persönliche Pfade enthalten)"),
    "hide_log": ("Hide local log", "Lokales Protokoll ausblenden"),
    "failed": ("Operation failed", "Vorgang fehlgeschlagen"),
    "recheck": ("Checking build tools again …", "Entwicklungswerkzeuge werden erneut geprüft …"),
    "confirm": ("Confirm installation", "Installation bestätigen"),
    "check_error": ("Setup cannot continue.", "Die Einrichtung kann nicht fortgesetzt werden."),
    "install_error": ("Build tool installation", "Installation der Entwicklungswerkzeuge"),
    "run_error": ("Could not run the build.", "Der Bau konnte nicht ausgeführt werden."),
    "prepare_error": ("Could not set up the game.", "Das Spiel konnte nicht eingerichtet werden."),
    "play_error": ("Could not start the game.", "Das Spiel konnte nicht gestartet werden."),
    "busy": ("Operation in progress", "Vorgang läuft"),
    "wait": ("Please wait for this operation to finish.", "Bitte warte, bis der Vorgang beendet ist."),
    "settings": ("Settings", "Einstellungen"),
    "language": ("Launcher language", "Launcher-Sprache"),
    "automatic": ("Automatic", "Automatisch"),
    "language_hint": (
        "Automatic uses German for German Windows installations and English otherwise. This only changes the launcher.",
        "Automatisch wählt Deutsch bei deutscher Windows-Anzeigesprache, sonst Englisch. Nur der Launcher wird umgestellt.",
    ),
    "scanning": (
        "Looking for controllers …",
        "Controller werden gesucht …",
    ),
    "unavailable": (
        "{name} · {slot} (offline)",
        "{name} · {slot} (getrennt)",
    ),
    "unsupported": (
        "No gamepad mapping for {devices}",
        "Keine Gamepad-Unterstützung für {devices}",
    ),
    "no_devices": (
        "No controller detected. Connect one and refresh. Keyboard input stays available.",
        "Kein Controller erkannt. Verbinde ein Gerät und aktualisiere die Liste. Die Tastatur bleibt nutzbar.",
    ),
    "discovery_failed": (
        "Could not check connected controllers. Retry or use Automatic.",
        "Geräteprüfung fehlgeschlagen. Versuche es erneut oder wähle Automatisch.",
    ),
    "after_setup": (
        "Controller detection is available after game setup.",
        "Nach der Einrichtung kannst du verbundene Controller auswählen.",
    ),
    "rescan": (
        "Select your controller again or choose Automatic in Settings.",
        "Wähle in den Einstellungen deinen Controller erneut aus oder nutze Automatisch.",
    ),
    "refresh": (
        "Refresh",
        "Aktualisieren",
    ),
    "keyboard": (
        "Keyboard",
        "Tastatur",
    ),
    "gamepad": (
        "Controller",
        "Controller",
    ),
    "defaults": (
        "Reset this tab",
        "Tab zurücksetzen",
    ),
    "unbound": (
        "Unassigned",
        "Unbelegt",
    ),
    "keyboard_hint": (
        "Esc and F11 are reserved for the PC menu and display.",
        "Esc und F11 bleiben für das PC-Menü und die Anzeige reserviert.",
    ),
    "gamepad_hint": (
        "Match each action to a controller input. Select (−) to invert a stick axis.",
        "Weise jeder Aktion eine Taste zu. Wähle (−), um eine Stickachse umzukehren.",
    ),
    "reset_invalid": (
        "The input profile is damaged. Open defaults? Saving will replace the old profile.",
        "Die Belegung ist beschädigt. Standardwerte öffnen? Speichern ersetzt das alte Profil.",
    ),
    "input_invalid": (
        "Open Controls and reset the damaged input profile before playing.",
        "Öffne Steuerung und setze das beschädigte Profil vor dem Spielen zurück.",
    ),
    "duplicate": (
        "Shared input for {first} and {second}. Both actions will trigger together.",
        "{first} und {second} sind doppelt belegt und lösen gemeinsam aus.",
    ),
    "default_hint": (
        "• Original binding    /    Save updates both tabs.",
        "• Originalbelegung    /    Speichern übernimmt beide Tabs.",
    ),
    "slot": ("Player 1 controller", "Controller für Spieler 1"),
    "slot_hint": (
        "The number distinguishes identical models. Refresh after connecting or removing a controller.",
        "Die Zahl unterscheidet gleiche Modelle. Aktualisiere die Liste nach dem Anschließen oder Trennen.",
    ),
    "updates": ("Updates", "Updates"),
    "auto_check": (
        "Check GitHub at startup, at most once a day",
        "Beim Start höchstens einmal täglich auf GitHub prüfen",
    ),
    "update_hint": (
        "Checks public releases including previews. No automatic downloads or installs.",
        "Prüft öffentliche Versionen inklusive Vorschauen. Kein automatischer Download oder Installation.",
    ),
    "check_now": ("Check now", "Jetzt prüfen"),
    "checking_now": ("Checking GitHub …", "GitHub wird geprüft …"),
    "offline": (
        "Could not check for updates. Try again later.",
        "Prüfung fehlgeschlagen. Versuche es später erneut.",
    ),
    "current": ("No newer compatible release found.", "Keine neuere passende Version gefunden."),
    "available": ("Update {tag}  ↗", "Update {tag}  ↗"),
    "save": ("Save", "Speichern"),
    "git_install": (
        "Install Git for Windows via WinGet? The build needs git.exe. Installation starts only if you choose Yes.",
        "Git für Windows über winget installieren? Der Bau braucht git.exe. Nur bei Ja wird die Installation gestartet.",
    ),
    "vs_install": (
        "Install Visual Studio 2022 Build Tools from Microsoft via WinGet? This downloads several GB. Installation starts only if you choose Yes.",
        "Visual Studio 2022 Build Tools von Microsoft über winget installieren? Der Download umfasst mehrere GB. Nur bei Ja wird die Installation gestartet.",
    ),
    "vs_repair": (
        "Add missing MSVC 14.44, Windows SDK 26100 and CMake components to {path} using Microsoft Visual Studio Installer? This downloads several GB. Installation starts only if you choose Yes.",
        "Fehlende Komponenten (MSVC 14.44, Windows SDK 26100, CMake) mit dem Microsoft Visual Studio Installer in {path} ergänzen? Der Download umfasst mehrere GB. Nur bei Ja wird die Installation gestartet.",
    ),
    "bad_iso": (
        "Check that your ISO is a supported European copy of SCES-53642.",
        "Prüfe, ob die ISO eine unterstützte europäische Ausgabe von SCES-53642 ist.",
    ),
}


GERMAN_GUIDE = r"""Ape Escape 3 PC  /  Kurzanleitung

1. Entpacke das Paket vollständig in einen kurzen, beschreibbaren Ordner, z. B. C:\Spiele\AE3. Halte zusätzlich zur ISO mindestens 12 GB frei.

2. Öffne AE3.cmd, wähle das ISO-Abbild deiner eigenen Europa-Disc (SCES-53642) und die gewünschte Leistung. Bei Bedarf bietet der Launcher die Installation der Microsoft Build Tools und von Git an.

3. Plane für den ersten Bau etwa 20–60 Minuten ein, je nach PC auch länger. Nach einer Unterbrechung wähle „Bau fortsetzen“.

4. Klicke auf „Spielen“. Beginne mit 1×. Die höheren Auflösungen 2× und 3× können zu Rucklern und verlangsamtem Spiel führen.

5. Unter „Einstellungen“ stellst du die Sprache des Launchers, den Controller für Spieler 1 und die optionale GitHub-Prüfung ein. Unter „Steuerung“ änderst du die Belegung für Tastatur und Controller.

6. Der Direktstart überspringt den Launcher ab dem nächsten Start. Halte beim Öffnen die Umschalttaste gedrückt, um ihn wieder anzuzeigen. Im Spiel erreichst du die Einstellungen über Esc. Gespeicherte Eingabebelegungen greifen im laufenden Spiel. Änderungen an der internen Auflösung gelten beim nächsten Spielstart.

Speichere im Spiel und schließe das Spielfenster normal. Sichere danach die Datei local\game\profile\slot0.ps2 vor einem Wechsel des Paketordners. Gib deine ISO oder Speicherkarte nicht in Fehlerberichten weiter.

Ausführliche Hinweise auf Englisch

"""
