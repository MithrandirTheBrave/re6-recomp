package io.github.iamwilmar.mhriseport;

// What identifies this game in the user's files: the rest of the start screen is the same in every port.
// Lo que distingue a este juego en los archivos del usuario: el resto de la pantalla de inicio es igual en cada port.
final class Game {
    static final String NAME = "Resident Evil 6";
    static final long APP_ID = 0x01002A000CD48000L;
    // The versions the port runs: the base game and its 1.0.2 update (the last one). Recognised by the build ID of the
    // ExeFS main (bytes 0x40-0x53 of the NSO header); the RomFS must be the same version (ROMFS_VERSION_MARKERS).
    static final String VERSION = "1.0.0 / 1.0.2";  // (shown on the start screen)
    static final String[] VERSIONS = {"1.0.0", "1.0.2"};
    static final String[] BUILD_IDS = {
        "2a797a895c35383b0c8052bc6e2b281b00000000",  // 1.0.0
        "061d2a06cd700785e987c42ce2d7223100000000",  // 1.0.2
    };
    // A file only that version's RomFS has (null: none; 1.0.2 adds the wrist strap notice), to tell a base RomFS from one
    // with the update applied.
    static final String[] ROMFS_VERSION_MARKERS = {null, "nativeNXx64/etc/strap_BM_NOMIP.tex"};

    // The index in VERSIONS of a main's build ID, -1 if the port doesn't know it.
    static int versionOf(String buildId) {
        for (int i = 0; i < BUILD_IDS.length; i++)
            if (BUILD_IDS[i].equals(buildId)) return i;
        return -1;
    }
    static final String ROMFS_MARKER = "nativeNXx64/serial.srt";  // relative to the RomFS root
    static final String UPDATE_MARKER = null;  // only present with the update applied (null: not checked)
    static final String DLC_MARKER = null;  // in the root of each DLC RomFS (null: game without DLC)

    private Game() {}
}
