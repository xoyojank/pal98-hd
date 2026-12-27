/* -*- mode: c; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// Copyright (c) 2009-2011, Wei Mingzhi <whistler_wmz@users.sf.net>.
// Copyright (c) 2011-2026, SDLPAL development team.
// All rights reserved.
//
// This file is part of SDLPAL.
//
// SDLPAL is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 3
// as published by the Free Software Foundation.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//

package com.sdlpal.sdlpal;

import org.libsdl.app.SDLActivity;

import android.content.Intent;
import android.os.*;
import android.util.*;
import android.media.*;
import android.net.Uri;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.concurrent.ConcurrentLinkedQueue;

import android.content.Context;
import android.view.Display;
import android.hardware.display.DisplayManager;
import android.view.Surface;

public class PalActivity extends SDLActivity {

    static {
        System.loadLibrary("SDL3");
        System.loadLibrary("main");
    }

    private static final String TAG = "sdlpal-debug";
    private static MediaPlayer mediaPlayer;

    public static native void setScreenSize(int width, int height);

    public static boolean crashed = false;

    //
    // 小地图副屏（minimap.c 通过 JNI 调这几个方法）
    //
    private static MinimapPresentation sMinimap;
    private static ByteBuffer sMinimapPixels;
    private static final ConcurrentLinkedQueue<int[]> sMinimapTaps = new ConcurrentLinkedQueue<>();

    // 能开 Presentation 的副屏：返回 {宽, 高}（按旋转后的实际显示方向），没有就返回 null
    public static int[] minimapDisplaySize() {
        if (mSingleton == null) {
            return null;
        }
        DisplayManager dm = (DisplayManager)mSingleton.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null) {
            return null;
        }
        for (Display d : dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if ((d.getFlags() & Display.FLAG_PRESENTATION) == 0) {
                continue;
            }
            int w = 0, h = 0;
            Display.Mode mode = d.getMode();
            if (mode != null) {
                w = mode.getPhysicalWidth();
                h = mode.getPhysicalHeight();
                int rot = d.getRotation();
                if (rot == Surface.ROTATION_90 || rot == Surface.ROTATION_270) {
                    int t = w;
                    w = h;
                    h = t;
                }
            }
            if (w <= 0 || h <= 0) {
                DisplayMetrics m = new DisplayMetrics();
                d.getRealMetrics(m);
                w = m.widthPixels;
                h = m.heightPixels;
            }
            if (w > 0 && h > 0) {
                return new int[] { w, h };
            }
        }
        return null;
    }

    public static boolean minimapOpen(final int width, final int height, final ByteBuffer pixels) {
        if (mSingleton == null) {
            return false;
        }
        DisplayManager dm = (DisplayManager)mSingleton.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null) {
            return false;
        }
        Display target = null;
        for (Display d : dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if ((d.getFlags() & Display.FLAG_PRESENTATION) != 0) {
                target = d;
                break;
            }
        }
        if (target == null) {
            return false;
        }

        final Display display = target;
        sMinimapPixels = pixels;
        sMinimapTaps.clear();
        mSingleton.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (sMinimap != null) {
                        sMinimap.dismiss();
                        sMinimap = null;
                    }
                    sMinimap = new MinimapPresentation(mSingleton, display, width, height);
                    sMinimap.show();
                } catch (Exception e) {
                    Log.e(TAG, "minimap presentation failed", e);
                    sMinimap = null;
                }
            }
        });
        return true;
    }

    public static void minimapFrame() {
        final MinimapPresentation presentation = sMinimap;
        final ByteBuffer pixels = sMinimapPixels;
        if (presentation == null || pixels == null || mSingleton == null) {
            return;
        }
        mSingleton.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    presentation.update(pixels);
                } catch (Exception e) {
                    Log.e(TAG, "minimap frame failed", e);
                }
            }
        });
    }

    public static void minimapClose() {
        final MinimapPresentation presentation = sMinimap;
        sMinimap = null;
        sMinimapPixels = null;
        if (presentation == null || mSingleton == null) {
            return;
        }
        mSingleton.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    presentation.dismiss();
                } catch (Exception e) {
                    Log.e(TAG, "minimap close failed", e);
                }
            }
        });
    }

    // 副屏上的点按（位图坐标），native 每帧取走
    static void minimapQueueTap(int x, int y) {
        sMinimapTaps.add(new int[] { x, y });
    }

    public static int[] minimapPollTaps() {
        if (sMinimapTaps.isEmpty()) {
            return null;
        }
        int[][] all = sMinimapTaps.toArray(new int[0][]);
        sMinimapTaps.clear();
        int[] flat = new int[all.length * 2];
        for (int i = 0; i < all.length; i++) {
            flat[i * 2] = all[i][0];
            flat[i * 2 + 1] = all[i][1];
        }
        return flat;
    }

    private static MediaPlayer JNI_mediaplayer_load(String filename){
        if (mediaPlayer == null) {
            mediaPlayer = new MediaPlayer();
        }
        mediaPlayer.reset();
        try {
            mediaPlayer.setDataSource(mSingleton.getApplicationContext(), Uri.fromFile(new File(filename)));
            mediaPlayer.setAudioStreamType(AudioManager.STREAM_MUSIC);
            mediaPlayer.prepare();
        } catch(IOException e) {
            Log.e(TAG, filename + " not available for playing, check");
        }
        return mediaPlayer;
    }

    @Override
    public void onCreate(Bundle savedInstanceState) {
        if (!MainActivity.restoreAppPaths(this)) {
            // Only MainActivity can ask for the game folder. This activity cannot end before
            // SDLActivity.onCreate has run, and SDL ends the process when it is created a
            // second time in it. So the process ends here, and the system starts MainActivity
            // in a new one.
            Intent intent = new Intent(this, MainActivity.class);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(intent);
            System.exit(0);
            return;
        }
        super.onCreate(savedInstanceState);

        DisplayMetrics metrics = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getMetrics(metrics);
        setScreenSize(metrics.widthPixels, metrics.heightPixels);

        // Newer systems no longer call onBackPressed() for this.
        if (Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                new OnBackInvokedCallback() {
                    @Override
                    public void onBackInvoked() {
                        moveTaskToBack(true);
                    }
                });
        }
    }

    // Back only leaves the game for now. Closing this activity would end the game, and with
    // it everything since the last save, which is easy to do by swiping from a screen edge.
    @Override
    public void onBackPressed() {
        moveTaskToBack(true);
    }

    @Override
    public void onDestroy() {
        minimapClose();
        super.onDestroy();
    }

    @Override
    protected void onPause() {
        if (!this.isFinishing() && mediaPlayer != null) {
            mediaPlayer.pause();
        }
        super.onPause();
    }

    @Override
    protected void onResume() {
        if (mediaPlayer != null) {
            mediaPlayer.start();
        }
        super.onResume();
    }
}
