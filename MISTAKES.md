# Wiederkehrende Fehler in diesem Repo

Klassen mit mindestens zwei Vorkommen, belegt aus dem Git-Log, den Review-Dateien unter
`~/Orchid/orchid-issues` und den Handoffs. Jede Klasse nennt den Check, der sie jetzt verhindert,
und den bzw. die Beleg-Commits. Rot/Grün-Belege stehen in `BELEGE.md`; die Selbsttests liegen in
`tools/lint_repo_test.py` (Debug-Struktur) und `tools/comments_test.py` (Kommentare).

## K1 · Geprüfte Größe aus dem Speichervertrauen statt aus dem gelesenen Byte-Count

Vorkommen: 2 (gleiche Ursache, zwei Dateien/Commits).

- `fdb0a5e715` „SystemVersion falls back when the Switch 2 version file reads short": prüfte die
  Version über `ReadAllBytes().size() == sizeof(FirmwareVersionFormat)`.
- `a2377c53c7` „read SystemVersion into a fixed-size buffer": dieselbe Stelle, `ReadAllBytes`
  allokiert die angekündigte RomFS-Größe und wirft `std::length_error`, bevor der Vergleich
  läuft. Fix: in einen festen Puffer mit `ReadObject` lesen und den Byte-Count prüfen.

Check: `read_all_bytes_size` in `tools/lint_repo.py`. Rot auf `a2377c53c7^`
(`.../set/system_settings_server.cpp:79`), grün auf `a2377c53c7` (Selbsttest) sowie auf dem
aktuellen Baum (`tools/lint_repo.py check`).

## K2 · Leerer Verzeichnis-Treffer wird zum Pfad relativ zum Arbeitsverzeichnis

Vorkommen: 2.

- `68c90b88b4`/`ee64f74728` bauen `FindUnversionedUpdate` um; `298413c009` behebt, dass
  `FindDirectory(...) / "control.nacp"` bei leerem Treffer relativ zum Arbeitsverzeichnis liest
  und ein fremdes `control.nacp` im cwd das Packen scheitern lässt.
- Gleiche Form: `93c57a1770` (K3) ist derselbe Fehlertyp für Env-Pfade; hier zählt der NUP-Fall
  doppelt (`ee64f74728` führt den Join ein, `298413c009` muss ihn entschärfen).

Check: `empty_path_join` in `tools/lint_repo.py`. Rot auf `298413c009^`
(`.../file_sys/nup_writer.cpp:213`), grün auf `298413c009` (Selbsttest) sowie auf dem aktuellen
Baum (`tools/lint_repo.py check`).

## K3 · Env-Basisverzeichnis ohne Absolut-/Leer-Prüfung

Vorkommen: 2.

- `93c57a1770` „ignore empty and relative XDG base directories": leeres/relatives
  `XDG_*_HOME` ließ Profil, Config und Cache relativ zum Arbeitsverzeichnis auflösen; leeres
  `HOME` ergab relative Defaults. Zwei verwandte Stellen (HOME und GetDataDirectory) im selben
  Commit.
- Dieselbe Klasse wie K2 (relativer Pfad aus einer ungeprüften Quelle).

Check: `env_path_without_absolute` in `tools/lint_repo.py`. Rot auf `93c57a1770^`
(`src/common/fs/path_util.cpp:412` und `:433`), grün auf `93c57a1770` (Selbsttest) sowie auf dem
aktuellen Baum (`tools/lint_repo.py check`).

## K4 · Zahlen aus einem Namen mit werfender/überlaufender Umwandlung

Vorkommen: 2.

- `97a8afbd3f` „a loose add-on version name too long for a number is skipped, not fatal":
  `std::stoull` auf einen Ordnernamen warf `std::out_of_range` bei 20+ Ziffern und brach den
  Boot ab; Fix ist `from_chars` in ein `optional`.
- `67d2154fce` „accept dotted update folder versions and fail on unreadable ones instead of
  dropping the update": führte `ParseVersionName`/`ParseDecimal` mit `from_chars` ein, statt
  einen unlesbaren Namen still zu verwerfen (`ParseDecimal(name).value_or(0)`).

Property-Test: `Loose add-on version names never abort the boot for any shape` in
`src/tests/core/loose_directory.cpp` (`[loose_addon_names]`). Rot auf dem alten `stoull`-Code,
grün auf HEAD. Ein zweiter Fall (NUP-Ordnernamen) deckt der bestehende
`NUP reads dotted update folder names at their limits`-Test mit ab.

## K5 · Test-Quelle in keinem Target / Test-Target baut nicht alle Fehler

Vorkommen: 2.

- `d22e6c21e6` „tests: build the FMZ tests and the debug stream contract, fail on unlisted test
  files": zwei Testdateien lagen in keinem Target und wurden nie gebaut/gelaufen; seither prüft
  das CMake-Configure jede `src/tests/**/*.cpp` gegen die Target-Liste.
- `64a85a9338` „let MSVC build the NUP writer test; list every error in the tests workflow" und
  `015a4deaae` „fix MSVC C4388/C4458; CI: keep building past the first failed TU": der CI-Build
  stoppte nach der ersten fehlerhaften TU und verdeckte weitere.

Check: durch Konstruktion beseitigt — `9110ce3bb4` ersetzte die manuelle Dateiliste und den
früheren `FATAL_ERROR`-Check in `src/tests/CMakeLists.txt` durch
`file(GLOB_RECURSE test_sources ... CONFIGURE_DEPENDS "*.cpp")` direkt in `add_executable(tests …)`
(Zeilen 7–23), sodass neue Testdateien automatisch im Target landen; für den CI-Build gilt weiter
`cmake --build ... -- -k 0` in `.github/workflows/tests.yml`. Kein künstlicher Rot-Nachbau nötig.

## K6 · Kommentar wiederholt den Code (Phase 3)

Vorkommen: mehrere. Die neue Ratchet-Regel greift nur auf neu/geändert hinzugefügten Zeilen
(kein Aufräumen der Upstream-Masse, siehe AGENTS.md/ADR 0001). Aufräumung der Orchid-eigenen
Fälle: `src/yuzu/modern/modern_library.cpp` und `sidebar.cpp` (6 Kommentare).

Check: `repetition` in `tools/comments.py`, Selbsttest in `tools/comments_test.py`. Rot auf einer
neu hinzugefügten Wiederholung (`// count` über `int count`), grün sonst.
