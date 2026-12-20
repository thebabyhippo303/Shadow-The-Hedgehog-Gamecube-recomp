// SPDX-License-Identifier: GPL-3.0-only
package org.nimbusrecomp.shadow;

import android.content.Context;
import android.net.Uri;
import android.net.wifi.WifiManager;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.system.Os;
import android.view.SurfaceHolder;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.File;
import java.util.ArrayList;

/** One game, in its own process: the host (libmain.so) runs as SDL's main with the arguments the launcher chose. */
public class GameActivity extends SDLActivity {
    static native void nativeSurfaceReady(boolean ready);

    private ParcelFileDescriptor disc;            // held open while the game runs: the host reads /proc/self/fd/N
    private WifiManager.MulticastLock lanLock;    // LAN play: the host's announcements arrive as broadcasts

    @Override protected void onCreate(Bundle state) {
        try {
            Os.setenv("NIMBUS_GAME_TITLE", "Shadow the Hedgehog", true);
            Os.setenv("NIMBUS_GAME_ID", getIntent().getStringExtra("game"), true);
            if (getIntent().getBooleanExtra("local2", false)) Os.setenv("NIMBUS_LOCAL_2P", "both", true);
            else Os.unsetenv("NIMBUS_LOCAL_2P");
        } catch (Exception ignored) {
        }
        if (getIntent().getStringExtra("lan") != null) {
            WifiManager wifi = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            if (wifi != null) { lanLock = wifi.createMulticastLock("shadow-lan"); lanLock.setReferenceCounted(false); lanLock.acquire(); }
        }
        super.onCreate(state);
    }

    @Override protected String[] getLibraries() { return new String[] {"SDL3", "main"}; }

    @Override protected String[] getArguments() {
        String game = getIntent().getStringExtra("game");
        File work = Paths.work(this);
        ArrayList<String> a = new ArrayList<>();
        a.add("--log"); a.add(Paths.log(this).getPath());
        try {
            disc = getContentResolver().openFileDescriptor(Uri.parse(getIntent().getStringExtra("disc")), "r");
        } catch (Exception e) {
            disc = null;
        }
        a.add("--core"); a.add(Paths.core(this, game).getPath());
        a.add("--disc"); a.add(disc != null ? "/proc/self/fd/" + disc.getFd() : "(the disc could not be opened)");
        a.add("--eop"); a.add(new File(getApplicationInfo().nativeLibraryDir, "libsagas_live_graphics.so").getPath());
        a.add("--eop-dir"); a.add(new File(work, "eop").getPath());
        a.add("--save-dir"); a.add(Paths.saves(this, game).getPath());
        for (String spec : getResources().getStringArray(R.array.idle_specs)) {
            if (spec.startsWith(game + "=")) {
                a.add("--idle");
                a.add(spec.substring(game.length() + 1));
                break;
            }
        }
        String lan = getIntent().getStringExtra("lan");
        if ("host".equals(lan)) { a.add("--lan-host"); a.add("--lan-name"); a.add(android.os.Build.MODEL); }
        if ("join".equals(lan)) {
            String address = getIntent().getStringExtra("hostAddress");
            a.add("--lan-join");
            a.add(address == null || address.isEmpty() ? "auto" : address);
            a.add("--lan-name"); a.add(android.os.Build.MODEL);
        }
        return a.toArray(new String[0]);
    }

    /** The drawing surface's coming and going goes to the renderer (it draws only while there is one). */
    @Override protected SDLSurface createSDLSurface(Context context) {
        return new SDLSurface(context) {
            @Override public void surfaceCreated(SurfaceHolder holder) { super.surfaceCreated(holder); nativeSurfaceReady(true); }
            @Override public void surfaceDestroyed(SurfaceHolder holder) { nativeSurfaceReady(false); super.surfaceDestroyed(holder); }
        };
    }

    @Override protected void onDestroy() {
        super.onDestroy();
        if (lanLock != null && lanLock.isHeld()) lanLock.release();
        try { if (disc != null) disc.close(); } catch (Exception ignored) { }
        System.exit(0);   // the next game starts in a fresh process
    }
}
