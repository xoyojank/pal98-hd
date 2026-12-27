/* -*- mode: java; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// 小地图副屏：在能开 Presentation 的副屏（AYN Thor 的下屏）上放一张 ImageView，
// 画面由 native（minimap.c）整幅推进来，点按换算成位图坐标后交回 native。
//

package com.sdlpal.sdlpal;

import android.app.Presentation;
import android.content.Context;
import android.graphics.Bitmap;
import android.view.Display;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.ImageView;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public class MinimapPresentation extends Presentation {

    private final int mWidth;
    private final int mHeight;
    private final Bitmap mBitmap;
    private final ImageView mView;
    private final int[] mPixels;

    public MinimapPresentation(Context context, Display display, int width, int height) {
        super(context, display);
        mWidth = width;
        mHeight = height;
        mBitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        mPixels = new int[width * height];
        mView = new ImageView(context);
    }

    @Override
    protected void onCreate(android.os.Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        // 副屏只是显示 + 触摸，不抢焦点：手柄和按键还是给游戏
        getWindow().setFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
        setCanceledOnTouchOutside(false);

        mView.setScaleType(ImageView.ScaleType.FIT_CENTER);
        mView.setBackgroundColor(0xFF0D0B08);
        mView.setImageBitmap(mBitmap);
        mView.setOnTouchListener(new View.OnTouchListener() {
            @Override
            public boolean onTouch(View v, MotionEvent event) {
                if (event.getAction() == MotionEvent.ACTION_DOWN) {
                    queueTap(v, event.getX(), event.getY());
                }
                return true;
            }
        });

        setContentView(mView);
    }

    // 视图坐标 -> 位图坐标（FIT_CENTER：等比缩放后居中）
    private void queueTap(View v, float x, float y) {
        float vw = v.getWidth(), vh = v.getHeight();
        if (vw <= 0 || vh <= 0) {
            return;
        }
        float scale = Math.min(vw / mWidth, vh / mHeight);
        float ox = (vw - mWidth * scale) / 2f;
        float oy = (vh - mHeight * scale) / 2f;
        int bx = (int)((x - ox) / scale);
        int by = (int)((y - oy) / scale);
        if (bx < 0 || by < 0 || bx >= mWidth || by >= mHeight) {
            return;
        }
        PalActivity.minimapQueueTap(bx, by);
    }

    // native 每帧调用（在 UI 线程上执行）：把整幅位图换上去。
    // native 写的是本机字节序的 0xAARRGGBB；这里按颜色值交给 setPixels，不依赖位图在内存里的字节序
    //（copyPixelsFromBuffer 在这台机器上会把 R 和 B 弄反）。
    public void update(ByteBuffer pixels) {
        ByteBuffer buf = pixels.duplicate();
        buf.order(ByteOrder.nativeOrder());
        buf.rewind();
        buf.asIntBuffer().get(mPixels);
        mBitmap.setPixels(mPixels, 0, mWidth, 0, 0, mWidth, mHeight);
        mView.invalidate();
    }
}
