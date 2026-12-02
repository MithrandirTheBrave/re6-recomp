package io.github.iamwilmar.mhriseport;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Locale;

// Tela de otimização: aparece entre a escolha dos arquivos do jogo (SetupActivity) e o início do jogo (GameActivity).
// Mostra a GPU, a lista de shaders ignorados (pipeline_skip.txt, escrita pelo runtime quando o driver trava) e o tamanho
// do cache de shaders. Permite limpar a lista, limpar os caches e ligar/desligar duas chaves do runtime (arquivos vazios
// na pasta de dados: no_pipeline_skip e no_warmup, ver nvn/flags.h). Não compila shaders por conta própria.
public final class OptimizeActivity extends Activity {

    static final String PREFS = "optimize", SKIP_KEY = "skip_screen";
    private static final String SKIP_LIST = "pipeline_skip.txt", FLAG_NO_SKIP = "no_pipeline_skip", FLAG_NO_WARMUP = "no_warmup";

    private static final int MATCH = LinearLayout.LayoutParams.MATCH_PARENT, WRAP = LinearLayout.LayoutParams.WRAP_CONTENT;
    private static final int BG = 0xFF08101A, PANEL = 0xFF0C1622, BRONZE = 0xFF1A3352, LIT = 0xFF1D3A5C;
    private static final int DIM = 0xFF8FA2B8, GOOD = 0xFF8FD8A8, ALERT = 0xFFFF9678;

    private final boolean pt = Locale.getDefault().getLanguage().equals("pt");
    private File data;
    private TextView info, status;
    private Button btnIgnore, btnWarmup, btnScreen;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        data = readDataFolder();
        boolean force = getIntent().getBooleanExtra("force", false);
        if (!force && getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(SKIP_KEY, false)) {
            launchGame();
            return;
        }
        build();
        refresh();
    }

    private String tr(String en, String ptBr) {
        return pt ? ptBr : en;
    }

    // A pasta de dados que o SetupActivity guardou em files/carpeta.txt
    private File readDataFolder() {
        try {
            String path = new String(Files.readAllBytes(new File(getFilesDir(), "carpeta.txt").toPath())).trim();
            return path.isEmpty() ? null : new File(path);
        } catch (IOException e) {
            return null;
        }
    }

    // ---- a tela ---------------------------------------------------------------------------------------------------------

    private void build() {
        int pad = dp(14);
        LinearLayout whole = new LinearLayout(this);
        whole.setOrientation(LinearLayout.VERTICAL);
        whole.setBackgroundColor(BG);

        TextView title = text(tr("OPTIMIZE BEFORE STARTING", "OTIMIZAR ANTES DE INICIAR"), 20, SettingsMenu.GOLD, true);
        title.setGravity(Gravity.CENTER);
        title.setPadding(pad * 2, pad, pad * 2, dp(8));
        whole.addView(title);

        ScrollView scroll = new ScrollView(this);
        LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(pad * 2, 0, pad * 2, pad);
        scroll.addView(body);
        whole.addView(scroll, new LinearLayout.LayoutParams(MATCH, 0, 1));

        info = text("…", 14, SettingsMenu.CREAM, false);
        info.setBackground(plate(PANEL, 2, 6));
        info.setPadding(dp(14), dp(10), dp(14), dp(10));
        info.setLineSpacing(dp(2), 1);
        body.addView(info, new LinearLayout.LayoutParams(MATCH, WRAP));

        button(body, tr("Clear the skipped-shader list", "Limpar a lista de shaders ignorados"), false, v -> clearSkipList());
        btnIgnore = button(body, "", false, v -> toggleFlag(FLAG_NO_SKIP));
        btnWarmup = button(body, "", false, v -> toggleFlag(FLAG_NO_WARMUP));
        button(body, tr("Clear shader caches", "Limpar caches de shaders"), false, v -> confirmClearCaches());
        btnScreen = button(body, "", false, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(SKIP_KEY, !p.getBoolean(SKIP_KEY, false)).apply();
            refresh();
        });

        status = text("", 14, SettingsMenu.GOLD, false);
        status.setGravity(Gravity.CENTER);
        status.setPadding(pad * 2, dp(6), pad * 2, dp(6));
        status.setVisibility(View.GONE);
        whole.addView(status);

        LinearLayout bottom = new LinearLayout(this);
        bottom.setGravity(Gravity.CENTER);
        bottom.setPadding(pad, 0, pad, dp(10));
        Button start = new Button(this);
        start.setText(tr("Start game", "Iniciar jogo"));
        start.setAllCaps(false);
        start.setTextColor(SettingsMenu.GOLD);
        start.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        start.setTypeface(Typeface.DEFAULT_BOLD);
        start.setBackground(states(BRONZE, LIT, 2, 6));
        start.setPadding(dp(24), 0, dp(24), 0);
        start.setOnClickListener(v -> launchGame());
        bottom.addView(start, new LinearLayout.LayoutParams(WRAP, dp(48)));
        whole.addView(bottom);

        whole.setOnApplyWindowInsetsListener((v, insets) -> {  // (os botões ficam acima da barra do sistema)
            v.setPadding(insets.getSystemWindowInsetLeft(), insets.getSystemWindowInsetTop(),
                    insets.getSystemWindowInsetRight(), insets.getSystemWindowInsetBottom());
            return insets;
        });
        setContentView(whole);
        start.requestFocus();
    }

    // Recalcula os números (numa thread: a pasta pode estar num cartão SD lento) e põe os textos dos botões
    private void refresh() {
        final File dir = data;
        new Thread(() -> {
            String gpuLine;
            boolean mali = false;
            if (dir == null) {
                gpuLine = tr("GPU: unknown", "GPU: desconhecida");
            } else {
                GpuInfo g = GpuInfo.read(dir);
                if (!g.known) {
                    gpuLine = tr("GPU: unknown until the game starts once", "GPU: desconhecida até o jogo abrir uma vez");
                } else {
                    String maker = g.vendor == 0x13B5 ? "ARM Mali" : g.vendor == 0x5143 ? "Qualcomm Adreno"
                            : "0x" + Integer.toHexString(g.vendor);
                    mali = g.vendor == 0x13B5;
                    gpuLine = "GPU: " + maker + (g.name.isEmpty() ? "" : " — " + g.name);
                }
            }
            int skipped = dir == null ? 0 : skipCount(dir);
            long cacheBytes = 0;
            if (dir != null) {
                File[] items = dir.listFiles();
                if (items != null) for (File f : items) if (isCache(f.getName())) cacheBytes += size(f);
            }
            StringBuilder sb = new StringBuilder(gpuLine).append('\n');
            sb.append(tr("Skipped shaders: ", "Shaders ignorados: ")).append(skipped < 0 ? "?" : Integer.toString(skipped)).append('\n');
            sb.append(tr("Shader caches: ", "Caches de shaders: ")).append(cacheBytes / (1024 * 1024)).append(" MB\n");
            sb.append(tr("Data folder: ", "Pasta de dados: ")).append(dir != null ? dir.getPath() : "—");
            if (mali && skipped > 0)
                sb.append("\n\n").append(tr("On Mali, skipped shaders make their objects disappear (missing arms, faces). Clearing the list gives them another try.",
                        "No Mali, shaders ignorados fazem os objetos sumirem (braços e rostos faltando). Limpar a lista dá outra chance a eles."));
            final String text = sb.toString();
            final boolean ignoring = dir != null && new File(dir, FLAG_NO_SKIP).exists();
            final boolean warmupOff = dir != null && new File(dir, FLAG_NO_WARMUP).exists();
            final boolean hide = getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(SKIP_KEY, false);
            runOnUiThread(() -> {
                info.setText(text);
                btnIgnore.setText(tr("Ignore the skip list: ", "Ignorar a lista de ignorados: ") + onOff(ignoring));
                btnWarmup.setText(tr("Shader warm-up in game: ", "Pré-aquecimento de shaders no jogo: ") + onOff(!warmupOff));
                btnScreen.setText(tr("Show this screen before the game: ", "Mostrar esta tela antes do jogo: ") + onOff(!hide));
            });
        }, "OptimizeInfo").start();
    }

    private String onOff(boolean on) {
        return on ? tr("ON", "LIGADO") : tr("OFF", "DESLIGADO");
    }

    // ---- ações ----------------------------------------------------------------------------------------------------------

    private void clearSkipList() {
        if (data == null) {
            say(tr("Choose a data folder first.", "Escolha uma pasta de dados primeiro."), ALERT);
            return;
        }
        File f = new File(data, SKIP_LIST);
        if (!f.exists()) {
            say(tr("The list is already empty.", "A lista já está vazia."), DIM);
        } else if (f.delete()) {
            say(tr("List cleared. The game will try those shaders again.", "Lista limpa. O jogo vai tentar esses shaders de novo."), GOOD);
        } else {
            say(tr("Could not delete the list.", "Não consegui apagar a lista."), ALERT);
        }
        refresh();
    }

    // As chaves do runtime: um arquivo vazio com o nome da chave na pasta de dados (se o mhr.ini nomeia a chave, ele manda)
    private void toggleFlag(String name) {
        if (data == null) {
            say(tr("Choose a data folder first.", "Escolha uma pasta de dados primeiro."), ALERT);
            return;
        }
        File f = new File(data, name);
        try {
            if (f.exists()) {
                if (!f.delete()) throw new IOException("delete");
            } else if (!f.createNewFile()) {
                throw new IOException("create");
            }
            say(tr("Saved. It applies when the game starts.", "Salvo. Vale quando o jogo iniciar."), GOOD);
        } catch (IOException e) {
            say(tr("Could not change this option.", "Não consegui mudar esta opção."), ALERT);
        }
        refresh();
    }

    private void confirmClearCaches() {
        if (data == null) {
            say(tr("Choose a data folder first.", "Escolha uma pasta de dados primeiro."), ALERT);
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle(tr("Clear shader caches?", "Limpar caches de shaders?"))
                .setMessage(tr("Saves and settings stay. The caches are rebuilt while you play, with short hitches.",
                        "Saves e configurações ficam. Os caches são refeitos enquanto você joga, com pequenas travadas."))
                .setPositiveButton(tr("Clear", "Limpar"), (d, w) -> clearCaches())
                .setNegativeButton(tr("Cancel", "Cancelar"), null)
                .show();
    }

    private void clearCaches() {
        final File dir = data;
        new Thread(() -> {
            long freed = 0;
            File[] items = dir.listFiles();
            if (items != null) {
                for (File f : items) {
                    if (!isCache(f.getName())) continue;
                    freed += size(f);
                    deleteTree(f);
                }
            }
            final long mb = freed / (1024 * 1024);
            runOnUiThread(() -> {
                say(tr("Caches cleared (", "Caches limpos (") + mb + " MB).", GOOD);
                refresh();
            });
        }, "ClearCaches").start();
    }

    private void launchGame() {
        startActivity(new Intent(this, GameActivity.class));
        overridePendingTransition(0, 0);
        finish();
    }

    // ---- arquivos -------------------------------------------------------------------------------------------------------

    // Os caches de shaders da pasta de dados (README: shaders/, pipelines*.bin, spirv.bin). Não toca em saves nem em ajustes.
    private static boolean isCache(String name) {
        return name.equals("shaders") || name.equals("spirv.bin") || (name.startsWith("pipelines") && name.contains(".bin"));
    }

    // Quantas linhas de ids a lista tem (sem a primeira, que é o cabeçalho); -1 se não deu para ler
    private static int skipCount(File dir) {
        File f = new File(dir, SKIP_LIST);
        if (!f.isFile()) return 0;
        try {
            int n = 0;
            for (String line : Files.readAllLines(f.toPath())) {
                line = line.trim();
                if (!line.isEmpty() && !line.startsWith("pipeline_skip")) n++;
            }
            return n;
        } catch (IOException | RuntimeException e) {
            return -1;
        }
    }

    private static long size(File f) {
        if (f.isFile()) return f.length();
        long total = 0;
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) total += size(k);
        return total;
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        f.delete();
    }

    // ---- aparência (as mesmas cores do SetupActivity) -------------------------------------------------------------------

    private void say(String s, int color) {
        status.setText(s);
        status.setTextColor(color);
        status.setVisibility(View.VISIBLE);
    }

    private Button button(LinearLayout parent, String label, boolean main, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(main ? SettingsMenu.GOLD : SettingsMenu.CREAM);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        if (main) b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setBackground(states(BRONZE, LIT, main ? 2 : 1, 6));
        b.setOnClickListener(click);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(MATCH, dp(46));
        lp.topMargin = dp(8);
        parent.addView(b, lp);
        return b;
    }

    private TextView text(String s, int sp, int color, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private GradientDrawable plate(int fill, int strokeDp, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setStroke(dp(strokeDp), SettingsMenu.EDGE);
        d.setCornerRadius(dp(radiusDp));
        return d;
    }

    private StateListDrawable states(int fill, int lit, int strokeDp, int radiusDp) {
        StateListDrawable s = new StateListDrawable();
        GradientDrawable on = plate(lit, strokeDp + 1, radiusDp);
        on.setStroke(dp(strokeDp + 1), SettingsMenu.GOLD);
        s.addState(new int[] {android.R.attr.state_pressed}, on);
        s.addState(new int[] {android.R.attr.state_focused}, on);
        s.addState(new int[0], plate(fill, strokeDp, radiusDp));
        return s;
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }
          }
