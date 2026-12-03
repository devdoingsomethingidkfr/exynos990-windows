package io.r8swoa.switcher;

import android.content.Context;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;

/** Runs to-windows.sh (bundled) as root; Mu.img comes from /sdcard/r8s-dualboot. */
final class Switcher {
    static final String DIR = "/sdcard/r8s-dualboot";

    /** Null when the phone looks ready, else why not. */
    static String check() {
        if (!new File(DIR, "Mu.img").isFile()) {
            return "No " + DIR + "/Mu.img. Run Setup-DualBoot.ps1 or Update-Phone.ps1 on the PC.";
        }
        return null;
    }

    /** Runs the switch. Returns the script's output; on success the phone restarts. */
    static String run(Context c) {
        try {
            File script = new File(c.getFilesDir(), "to-windows.sh");
            try (InputStream in = c.getAssets().open("to-windows.sh");
                 OutputStream out = new FileOutputStream(script)) {
                byte[] b = new byte[8192];
                int n;
                while ((n = in.read(b)) > 0) out.write(b, 0, n);
            }
            Process p = new ProcessBuilder("su", "-c", "sh '" + script.getAbsolutePath() + "' " + DIR)
                    .redirectErrorStream(true).start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line;
                while ((line = r.readLine()) != null) sb.append(line).append('\n');
            }
            int code = p.waitFor();
            if (code != 0 && sb.length() == 0) {
                sb.append("su failed (exit ").append(code).append("). In KernelSU Next, open Superuser and allow \"Windows\".");
            }
            return sb.toString().trim();
        } catch (Exception e) {
            return "Couldn't run su: " + e.getMessage() + "\nIn KernelSU Next, open Superuser and allow \"Windows\".";
        }
    }
}
