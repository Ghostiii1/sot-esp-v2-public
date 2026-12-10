SoT External ESP - WIP
======================

kb mehr


Was ist das eigentlich
----------------------

Also basically ein ESP für Sea of Thieves. Du siehst halt Boxen um
Schiffe, Spieler und Loot - auch durch Nebel und Inseln und so weit
weg wie du es  wolltest. External heißt es wird NICHT ins Spiel injected,
sondern läuft nebenbei und liest nur mit.

Zwei Teile:
  - sotdrv.sys = kleiner Kernel-Driver. Wird nicht installiert,
    sondern nur in RAM geladen mit KDU. Beim Reboot ist der weg,
    also safe. Im aktuellen External-ESP-Flow macht er nur Reads
    (MmCopyVirtualMemory) auf SoT-Memory, nix anderes.
    Hinweis: im Driver-Code liegt noch Legacy-Code vom alten
    Ping-DLL-Pfad (APC-Injection, Thread-Hijack). Wird aktuell
    NICHT aufgerufen, ist Dead Code - würde nur wieder aktiv wenn
    jemand den alten Ping-Pfad (BUILD_PING2.bat in alt/) manuell
    reaktiviert.
  - SeaOverlay.exe = das transparente Fenster was du siehst. Sitzt
    über SoT, fragt den Driver "wo ist Schiff X" und malt ne Box
    dahin. Done.

EAC merkt das Spiel-intern erstmal nicht weil extern. Aber EAC kann
den Driver im System sehen - deswegen EAC-Warnung unten lesen bevor
du dich wunderst warum du Shadow-Ban bekommst bei mir 48 test oder so alle safe nur 2 warung bekommen.


Was du siehst wenn du's startest
--------------------------------

  1. MASTER.bat doppelklicken, UAC-Ja klicken
  2. Schwarze Konsole baut kurz, wartet dann auf SoT
  3. SoT starten, bis Outpost rein
  4. Oben links im Spiel kommt grauer Text (das Overlay-HUD)
  5. F8 = Menü auf, F9 = scannen
  6. Läuft's richtig? Boxen um Schiffe + Spieler


Brauchst halt zum Bauen weil weil yk ?
-----------------------

  Visual Studio 2019 oder 2022 mit C++ + WDK
  CMake 3.20+
  Admin, Windows 10/11 x64
  Defender-Ausnahme für den Ordner (sonst killt der KDU weg)
  HVCI aus (sonst mapped KDU nix)


Install - zwei Wege, nimm was du willst
---------------------------------------

Weg A (lazy, aber AV mault):
  Repo saugen, Defender-Ausnahme für den Ordner setzen, fertig.
  kdu.exe ist schon drin. AV wird meckern weil KDU als HackTool
  erkannt wird (ist aber nur ein open-source Driver-Loader, chill).
  Ausnahme setzen und weitergehen.

Weg B (clean, kein AV-Drama):
  Repo saugen, kernel_loaders\KDU\ und kernel_loaders\KDU_src\
  komplett löschen. KDU 1.5.0 direkt vom Original holen:
    https://github.com/hfiref0x/KDU/releases
  Entpacken, Inhalt rein nach kernel_loaders\KDU\ (so dass kdu.exe
  wieder unter kernel_loaders\KDU\kdu.exe liegt). Done, kein AV-Flag
  auf deinem Clone.


Starten
-------

MASTER.bat im Unterordner "was ein zwerg starten soll," als Admin
ausführen. Die macht alles selber: baut Driver + Overlay, wartet
bis SoTGame.exe läuft, startet Overlay, lädt Driver. Ein Klick,
ein UAC-Ja, Rest ist auto.


So checkst du ob's läuft
------------------------

  1. SoT komplett in ein Outpost reinladen (NICHT nur Main-Menu,
     sonst sind keine actors da)
  2. Overlay-HUD sollte oben links sein (grauer Text)
  3. F8 drücken -> Menü geht auf
  4. F9 drücken während du im Spiel bist -> triggert Scan
  5. Im HUD sollte danach stehen:
       gi=... lp=... pc=... actors=...
     Wenn actors > 0 -> Scan hat getroffen, Boxen rendern
  6. Wenn alles bei 0 bleibt -> SoT hat gepatched, Offsets sind alt.
     Logs sind hier: C:\Users\Public\sot_reflection.log

Wenn Overlay garnicht erst startet: EAC_DIAGNOSE.bat (im Root)
laufen lassen, Log in Notepad lesen, da steht meistens drin was
blockt.


EAC-Warnung
-----------

SoT hat EAC. Ist ein Zwerg bewusst daher deine Entscheidung ob du
es testen willst. Bei mir 48h getestet - alles safe, nur 2 Warnungen
bekommen, sollte bei dir genauso laufen ig.


Für Devs / nächste KI oder ka was
---------------------

AI_HANDOFF.txt lesen - da steht die ganze Technik drin (Offsets,
Scanner-Logik, was broken ist, was als nächstes zu bauen ist).
Komplett technisch, nicht für "nur ausprobieren" - wenn du am Code
weitermachst, ist das deine Bibel.


Cya
