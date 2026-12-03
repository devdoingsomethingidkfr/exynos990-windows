package io.r8swoa.switcher;

import android.app.Activity;
import android.app.AlertDialog;
import android.os.Bundle;

public class MainActivity extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        String problem = Switcher.check();
        if (problem != null) {
            show("Can't start Windows", problem);
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("Restart into Windows?")
                .setMessage("The phone restarts into Windows right away. Save your work first.\n\n"
                        + "To come back: \"Restart to Android\" on the Windows desktop.")
                .setPositiveButton("Restart", (d, w) -> {
                    AlertDialog wait = new AlertDialog.Builder(this).setMessage("Switching...")
                            .setCancelable(false).show();
                    new Thread(() -> {
                        String out = Switcher.run(this);
                        runOnUiThread(() -> {
                            wait.dismiss();
                            show("Didn't switch", out);   // only reached if the phone didn't restart
                        });
                    }).start();
                })
                .setNegativeButton("Cancel", (d, w) -> finish())
                .setOnCancelListener(d -> finish())
                .show();
    }

    private void show(String title, String msg) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(msg)
                .setPositiveButton("OK", (d, w) -> finish())
                .setOnCancelListener(d -> finish())
                .show();
    }
}
