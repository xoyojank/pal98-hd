/* -*- mode: c; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// 小地图（副屏）。规则参考 IllegalCreed/type-pal 的 packages/game/src/tools/minimap-*.ts，
// 画法改成在 CPU 上直接出 ARGB 位图，再整幅推给副屏（Android 上是 Presentation）。
//
// 坐标合同（和游戏自己的画法一致）：
//   · 底图按 rect=(0,0) 画整张地图，地块位图的左上角落在「世界坐标 - (16, 8)」；
//     游戏里精灵是按世界坐标画的，所以世界坐标 (x, y) 在底图上就是像素 (x, y)。
//   · 地图 64x128 块，世界范围约 0..2064，底图边长取 2080。
//   · 白框 = 当前可视范围：视口左上角的世界坐标起，320x200。
//

#include "main.h"
#include "minimap.h"

#define MM_BUF             2080      // 底图（世界像素）边长：(64 + 1) * 32
#define MM_BASE            640       // 缩略底图边长
#define MM_VIEW_W          320       // 可视范围（白框）
#define MM_VIEW_H          200
#define MM_SCRIPT_LIMIT    400       // 扫触发脚本的条数上限
#define MM_FRAME_MS        100       // 最快每 100 毫秒重画一帧（游戏逻辑本来就 10 帧）
#define MM_WALK_TIMEOUT_MS 400       // 这么久没有新的行走帧，就当角色不能走（对话、菜单、战斗、切场景）
#define MM_RETRY_MS        2000      // 没有副屏时隔这么久再问一次
#define MM_PALETTE_MS      500       // 调色板变了（昼夜、淡入淡出）最多隔这么久重建底图
#define MM_MAX_POINTS      2048

enum
{
   MM_KIND_OTHER = 0,
   MM_KIND_ITEM,          // 给东西：道具 / 金钱 / 法术
   MM_KIND_TELEPORT       // 切场景：传送门，不标
};

enum
{
   MM_BTN_ZOOM_IN = 0,
   MM_BTN_ZOOM_OUT,
   MM_BTN_NPC,
   MM_BTN_ITEMS,
   MM_BTN_COUNT
};

// 缩放档：视野的世界像素宽度。小下标 = 缩得小，全图正好铺满。
static const int s_rgZoomWorldWidths[] = { 2080, 1280, 960, 640 };
#define MM_ZOOM_COUNT      ((int)(sizeof(s_rgZoomWorldWidths) / sizeof(s_rgZoomWorldWidths[0])))
#define MM_ZOOM_DEFAULT    (MM_ZOOM_COUNT - 1)   // 默认放到最大（640 世界像素宽），按 − 往外缩

#define MM_COLOR(r, g, b)  ((Uint32)(0xFF000000u | ((Uint32)(r) << 16) | ((Uint32)(g) << 8) | (Uint32)(b)))

typedef struct tagMMPOINT
{
   int      x, y;
} MMPOINT;

static struct
{
   BOOL        fInit;
   BOOL        fOpen;
   int         iOutW, iOutH;
   Uint32     *pOut;                 // ARGB8888，整幅副屏位图

   int         iIdxMap;              // 索引图是哪张地图的
   BYTE       *pIdx;                 // MM_BUF x MM_BUF，调色板索引
   Uint32     *pBase;                // MM_BASE x MM_BASE，ARGB
   SDL_Color   rgPal[256];
   BOOL        fBaseValid;
   Uint64      qwBaseTime;

   int         iZoom;
   BOOL        fShowNpc;
   BOOL        fShowItems;

   Uint64      qwNextRender;
   Uint64      qwNextRetry;

   SDL_Rect    rgBtn[MM_BTN_COUNT];
} g_mm;

static MMPOINT   s_rgNpc[MM_MAX_POINTS];
static MMPOINT   s_rgItem[MM_MAX_POINTS];
static int       s_nNpc, s_nItem;

//
// 裁剪框（半开区间）：定位点和白框只画在小地图里，别画到外面那一圈窄边
//
static int       s_clipX0, s_clipY0, s_clipX1, s_clipY1;

//
// 只在角色能走的时候显示地图：MINIMAP_Frame 每次记下时刻，MINIMAP_Tick 发现太久没有新的行走帧就清掉。
// 进了游戏但还没轮到玩家行动（过场、对话）时，副屏先铺一张黑屏，等有行走帧再画地图。
//
static Uint64    s_qwLastWalk;
static BOOL      s_fShown;      // 副屏上现在是地图
static BOOL      s_fBlank;      // 副屏上现在是黑屏

//
// 得到物品 / 金钱 / 法术后的提示：脚本停在那儿等按键，没有行走帧，小地图先留着（见 MINIMAP_Hold）
//
#define MM_HOLD_MS         15000
static Uint64    s_qwHoldUntil;

//
// 平台侧：副屏
//
#if defined(__ANDROID__)
# define MM_PlatSize      PAL_MinimapPlatformSize
# define MM_PlatOpen      PAL_MinimapPlatformOpen
# define MM_PlatPresent   PAL_MinimapPlatformPresent
# define MM_PlatClose     PAL_MinimapPlatformClose
# define MM_PlatPollTaps  PAL_MinimapPlatformPollTaps
#else
//
// 桌面端没有副屏。调试用：
//   SDLPAL_MINIMAP_OUT=文件.bmp   每一帧存成 BMP（最多每 500 毫秒一张）
//   SDLPAL_MINIMAP_SIZE=宽x高     位图尺寸，缺省 620x540
//   SDLPAL_MINIMAP_TAP=x,y;x,y    模拟副屏上的点按（位图坐标），各生效一次
//
static char     s_szDumpPath[PAL_MAX_PATH];
static int      s_iDumpW = 620, s_iDumpH = 540;
static Uint64   s_qwNextDump;

static BOOL
MM_DesktopSize(
   int            *piWidth,
   int            *piHeight
)
{
   const char *pszPath = SDL_getenv("SDLPAL_MINIMAP_OUT");
   const char *pszSize;

   if (pszPath == NULL || *pszPath == '\0')
   {
      return FALSE;
   }
   strncpy(s_szDumpPath, pszPath, sizeof(s_szDumpPath) - 1);
   s_szDumpPath[sizeof(s_szDumpPath) - 1] = '\0';

   pszSize = SDL_getenv("SDLPAL_MINIMAP_SIZE");
   if (pszSize != NULL)
   {
      int w = 0, h = 0;
      if (sscanf(pszSize, "%dx%d", &w, &h) == 2 && w >= 64 && h >= 64 && w <= 4096 && h <= 4096)
      {
         s_iDumpW = w;
         s_iDumpH = h;
      }
   }

   *piWidth = s_iDumpW;
   *piHeight = s_iDumpH;
   return TRUE;
}

static BOOL
MM_DesktopOpen(
   int             iWidth,
   int             iHeight,
   void           *pPixels
)
{
   return TRUE;
}

static VOID
MM_DesktopPresent(
   VOID
)
{
   SDL_Surface *pSurface;
   Uint64       qwNow = SDL_GetTicks();

   if (qwNow < s_qwNextDump)
   {
      return;
   }
   s_qwNextDump = qwNow + 500;

   pSurface = SDL_CreateSurfaceFrom(g_mm.iOutW, g_mm.iOutH, SDL_PIXELFORMAT_ARGB8888,
      g_mm.pOut, g_mm.iOutW * 4);
   if (pSurface != NULL)
   {
      SDL_SaveBMP(pSurface, s_szDumpPath);
      SDL_DestroySurface(pSurface);
   }
}

static VOID
MM_DesktopClose(
   VOID
)
{
}

static int
MM_DesktopPollTaps(
   int            *pXY,
   int             iMaxPairs
)
{
   static BOOL  s_fTapsRead = FALSE;
   static int   s_rgTaps[16];
   static int   s_nTaps = 0;
   int          n;

   if (!s_fTapsRead)
   {
      const char *p = SDL_getenv("SDLPAL_MINIMAP_TAP");

      s_fTapsRead = TRUE;
      while (p != NULL && *p != '\0' && s_nTaps < 8)
      {
         int          x = 0, y = 0;
         const char  *q;

         if (sscanf(p, "%d,%d", &x, &y) != 2)
         {
            break;
         }
         s_rgTaps[s_nTaps * 2] = x;
         s_rgTaps[s_nTaps * 2 + 1] = y;
         s_nTaps++;

         q = strchr(p, ';');
         if (q == NULL)
         {
            break;
         }
         p = q + 1;
      }
   }

   //
   // 按钮位置要等第一帧画完才有
   //
   if (s_nTaps == 0 || g_mm.rgBtn[0].w == 0)
   {
      return 0;
   }

   n = (s_nTaps < iMaxPairs) ? s_nTaps : iMaxPairs;
   memcpy(pXY, s_rgTaps, n * 2 * sizeof(int));
   memmove(s_rgTaps, s_rgTaps + n * 2, (s_nTaps - n) * 2 * sizeof(int));
   s_nTaps -= n;
   return n;
}

# define MM_PlatSize      MM_DesktopSize
# define MM_PlatOpen      MM_DesktopOpen
# define MM_PlatPresent   MM_DesktopPresent
# define MM_PlatClose     MM_DesktopClose
# define MM_PlatPollTaps  MM_DesktopPollTaps
#endif

static VOID
MM_EnsureInit(
   VOID
)
{
   if (g_mm.fInit)
   {
      return;
   }
   memset(&g_mm, 0, sizeof(g_mm));
   g_mm.fInit = TRUE;
   g_mm.iIdxMap = -1;
   g_mm.iZoom = MM_ZOOM_DEFAULT;
   g_mm.fShowNpc = TRUE;
   g_mm.fShowItems = FALSE;      // 宝物点默认不显示，按按钮或 I 键再开
}

//
// 底图：解码地块的 RLE 位图，直接写进索引图（不走 GPU，也不走 PAL_RLEBlitToSurface，
// 后者在开着 GPU 时对不在 GPU 上的表面什么都不画）。
//
static VOID
MM_BlitRLE(
   LPCBITMAPRLE   lpBitmap,
   BYTE          *pDst,
   int            iDstW,
   int            iDstH,
   int            dx,
   int            dy
)
{
   const BYTE *p = lpBitmap;
   int         iWidth, iHeight, iLen, i, iSrcX, x, y, j;
   BYTE        T;

   if (p == NULL)
   {
      return;
   }

   if (p[0] == 0x02 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x00)
   {
      p += 4;
   }

   iWidth = p[0] | (p[1] << 8);
   iHeight = p[2] | (p[3] << 8);
   p += 4;

   iLen = iWidth * iHeight;
   iSrcX = 0;
   y = dy;

   for (i = 0; i < iLen;)
   {
      T = *p++;
      if ((T & 0x80) && T <= 0x80 + iWidth)
      {
         //
         // 一段透明像素
         //
         i += T - 0x80;
         iSrcX += T - 0x80;
         while (iSrcX >= iWidth)
         {
            iSrcX -= iWidth;
            y++;
         }
      }
      else
      {
         for (j = 0; j < T; j++)
         {
            x = dx + iSrcX;
            if (y >= 0 && y < iDstH && x >= 0 && x < iDstW)
            {
               pDst[y * iDstW + x] = p[j];
            }
            if (++iSrcX >= iWidth)
            {
               iSrcX -= iWidth;
               y++;
            }
         }
         p += T;
         i += T;
      }
   }
}

static VOID
MM_BuildIndex(
   LPCPALMAP      lpMap
)
{
   int   x, y, h, layer;

   if (g_mm.pIdx == NULL)
   {
      g_mm.pIdx = (BYTE *)SDL_malloc(MM_BUF * MM_BUF);
      if (g_mm.pIdx == NULL)
      {
         return;
      }
   }
   memset(g_mm.pIdx, 0, MM_BUF * MM_BUF);
   for (layer = 0; layer < 2; layer++)
   {
      for (y = 0; y < 128; y++)
      {
         for (h = 0; h < 2; h++)
         {
            for (x = 0; x < 64; x++)
            {
               LPCBITMAPRLE lpBitmap = PAL_MapGetTileBitmap((BYTE)x, (BYTE)y, (BYTE)h,
                  (BYTE)layer, lpMap);

               if (lpBitmap == NULL)
               {
                  if (layer)
                  {
                     continue;
                  }
                  lpBitmap = PAL_MapGetTileBitmap(0, 0, 0, (BYTE)layer, lpMap);
               }
               MM_BlitRLE(lpBitmap, g_mm.pIdx, MM_BUF, MM_BUF,
                  x * 32 + h * 16 - 16, y * 16 + h * 8 - 8);
            }
         }
      }
   }

   g_mm.iIdxMap = lpMap->iMapNum;
   g_mm.fBaseValid = FALSE;
}

//
// 索引图 + 当前调色板 -> 缩略底图（面积平均）。
//
static VOID
MM_BuildBase(
   VOID
)
{
   SDL_Color *pPal = VIDEO_GetPalette();
   int        bx, by, x, y;

   if (g_mm.pIdx == NULL || pPal == NULL)
   {
      return;
   }
   if (g_mm.pBase == NULL)
   {
      g_mm.pBase = (Uint32 *)SDL_malloc(MM_BASE * MM_BASE * sizeof(Uint32));
      if (g_mm.pBase == NULL)
      {
         return;
      }
   }

   memcpy(g_mm.rgPal, pPal, sizeof(g_mm.rgPal));

   for (by = 0; by < MM_BASE; by++)
   {
      int y0 = by * MM_BUF / MM_BASE;
      int y1 = (by + 1) * MM_BUF / MM_BASE;

      if (y1 <= y0) y1 = y0 + 1;

      for (bx = 0; bx < MM_BASE; bx++)
      {
         int x0 = bx * MM_BUF / MM_BASE;
         int x1 = (bx + 1) * MM_BUF / MM_BASE;
         unsigned r = 0, g = 0, b = 0, n = 0;

         if (x1 <= x0) x1 = x0 + 1;

         for (y = y0; y < y1; y++)
         {
            const BYTE *pRow = g_mm.pIdx + y * MM_BUF;

            for (x = x0; x < x1; x++)
            {
               BYTE idx = pRow[x];

               r += pPal[idx].r;
               g += pPal[idx].g;
               b += pPal[idx].b;
               n++;
            }
         }

         g_mm.pBase[by * MM_BASE + bx] = MM_COLOR(r / n, g / n, b / n);
      }
   }

   g_mm.fBaseValid = TRUE;
   g_mm.qwBaseTime = SDL_GetTicks();
}

//
// 事件对象分类：从触发脚本入口线性扫到结束（0x0000），最多 MM_SCRIPT_LIMIT 条。
// 给东西的算宝物点，切场景的算传送门，其余算普通。这是工具标记，不保证脚本一定可达。
//
static int
MM_Classify(
   WORD           wScriptEntry
)
{
   LPSCRIPTENTRY pScript;
   BOOL          fTeleport = FALSE;
   int           i;

   if (wScriptEntry == 0 || gpGlobals->g.lprgScriptEntry == NULL)
   {
      return MM_KIND_OTHER;
   }

   for (i = wScriptEntry;
      i < gpGlobals->g.nScriptEntry && i < (int)wScriptEntry + MM_SCRIPT_LIMIT; i++)
   {
      pScript = &(gpGlobals->g.lprgScriptEntry[i]);

      switch (pScript->wOperation)
      {
      case 0x0000:
         //
         // 脚本结束
         //
         return fTeleport ? MM_KIND_TELEPORT : MM_KIND_OTHER;

      case 0x001F:
         //
         // 得到物品
         //
         if (pScript->rgwOperand[0] > 0 && (SHORT)(pScript->rgwOperand[1]) >= 0)
         {
            return MM_KIND_ITEM;
         }
         break;

      case 0x001E:
         //
         // 金钱（正数是得到）
         //
         if ((SHORT)(pScript->rgwOperand[0]) > 0)
         {
            return MM_KIND_ITEM;
         }
         break;

      case 0x0055:
         //
         // 学会法术
         //
         if (pScript->rgwOperand[0] > 0)
         {
            return MM_KIND_ITEM;
         }
         break;

      case 0x0059:
         //
         // 切换场景
         //
         fTeleport = TRUE;
         break;

      default:
         break;
      }
   }

   return fTeleport ? MM_KIND_TELEPORT : MM_KIND_OTHER;
}

static VOID
MM_CollectPoints(
   VOID
)
{
   int   i, iFirst, iEnd;

   s_nNpc = s_nItem = 0;

   if (gpGlobals->wNumScene == 0 || gpGlobals->wNumScene >= MAX_SCENES)
   {
      return;
   }

   iFirst = gpGlobals->g.rgScene[gpGlobals->wNumScene - 1].wEventObjectIndex;
   iEnd = gpGlobals->g.rgScene[gpGlobals->wNumScene].wEventObjectIndex;

   for (i = iFirst; i < iEnd; i++)
   {
      LPEVENTOBJECT p = &(gpGlobals->g.lprgEventObject[i]);
      int           iKind;

      //
      // 和场景绘制同一套可见性：隐藏、负状态、消失计时中都不画
      //
      if (p->sState == kObjStateHidden || p->sState < 0 || p->sVanishTime > 0)
      {
         continue;
      }

      iKind = MM_Classify(p->wTriggerScript);
      if (iKind == MM_KIND_TELEPORT)
      {
         continue;
      }

      if (iKind == MM_KIND_ITEM)
      {
         if (s_nItem < MM_MAX_POINTS)
         {
            s_rgItem[s_nItem].x = (SHORT)p->x;
            s_rgItem[s_nItem].y = (SHORT)p->y;
            s_nItem++;
         }
      }
      else if (p->wSpriteNum > 0 && s_nNpc < MM_MAX_POINTS)
      {
         s_rgNpc[s_nNpc].x = (SHORT)p->x;
         s_rgNpc[s_nNpc].y = (SHORT)p->y;
         s_nNpc++;
      }
   }
}

//
// 位图上的基本画法
//
static VOID
MM_FillRect(
   int            x,
   int            y,
   int            w,
   int            h,
   Uint32         rgba
)
{
   int i, j;

   for (j = 0; j < h; j++)
   {
      int yy = y + j;

      if (yy < s_clipY0 || yy >= s_clipY1)
      {
         continue;
      }
      for (i = 0; i < w; i++)
      {
         int xx = x + i;

         if (xx >= s_clipX0 && xx < s_clipX1)
         {
            g_mm.pOut[yy * g_mm.iOutW + xx] = rgba;
         }
      }
   }
}

static VOID
MM_FrameRect(
   int            x,
   int            y,
   int            w,
   int            h,
   int            iThickness,
   Uint32         rgba
)
{
   MM_FillRect(x, y, w, iThickness, rgba);
   MM_FillRect(x, y + h - iThickness, w, iThickness, rgba);
   MM_FillRect(x, y, iThickness, h, rgba);
   MM_FillRect(x + w - iThickness, y, iThickness, h, rgba);
}

//
// 实心圆 + 一圈描边（定位点）
//
static VOID
MM_Dot(
   double         cx,
   double         cy,
   double         r,
   Uint32         rgbaFill,
   Uint32         rgbaStroke
)
{
   int    x, y, iR = (int)(r + 1);
   double rIn = r - (r > 3 ? r / 4 : 1);

   for (y = -iR; y <= iR; y++)
   {
      for (x = -iR; x <= iR; x++)
      {
         double d2 = (double)x * x + (double)y * y;
         int    px = (int)(cx + x), py = (int)(cy + y);

         if (px < s_clipX0 || px >= s_clipX1 || py < s_clipY0 || py >= s_clipY1)
         {
            continue;
         }
         if (d2 <= r * r)
         {
            g_mm.pOut[py * g_mm.iOutW + px] = (d2 > rIn * rIn) ? rgbaStroke : rgbaFill;
         }
      }
   }
}

//
// 文字：用游戏自己的字形（font.c），按整数倍放大后画到位图上
//
static VOID
MM_DrawGlyph(
   int            x,
   int            y,
   int            iScale,
   const BYTE    *pMask,
   int            w,
   int            h,
   Uint32         rgba
)
{
   int i, j;

   for (j = 0; j < h; j++)
   {
      for (i = 0; i < w; i++)
      {
         if (pMask[j * w + i])
         {
            MM_FillRect(x + i * iScale, y + j * iScale, iScale, iScale, rgba);
         }
      }
   }
}

// rgbaShadow 为 0 时不画阴影
static VOID
MM_DrawText(
   int            x,
   int            y,
   int            iScale,
   const char    *psz,
   Uint32         rgba,
   Uint32         rgbaShadow
)
{
   BYTE rgMask[16 * 16];
   int  gw, gh, gox, goy;

   for (; *psz != '\0'; psz++)
   {
      if (!PAL_GetGlyphMask((uint16_t)(unsigned char)*psz, rgMask, &gw, &gh, &gox, &goy))
      {
         continue;
      }

      if (rgbaShadow != 0)
      {
         MM_DrawGlyph(x + (gox + 1) * iScale, y + (goy + 1) * iScale, iScale, rgMask, gw, gh, rgbaShadow);
      }
      MM_DrawGlyph(x + gox * iScale, y + goy * iScale, iScale, rgMask, gw, gh, rgba);

      x += (gw + 1) * iScale;
   }
}

static VOID
MM_Render(
   VOID
)
{
   const int    W = g_mm.iOutW, H = g_mm.iOutH;
   Uint32      *pOut = g_mm.pOut;
   int          iMargin, iOutW, iOutH, ox, oy, iRef;
   int          iViewW, iViewH, iViewX, iViewY;
   int          iPlayerX, iPlayerY, px, py, i;
   double       dScale, dBoxX, dBoxY, dBoxW, dBoxH;
   int         *pIX0 = NULL, *pIX1 = NULL, *pIY0 = NULL, *pIY1 = NULL;
   float       *pFX = NULL, *pFY = NULL;
   int          iBtnSize, iBtnGap, iBtnX, iBtnY;

   for (i = 0; i < W * H; i++)
   {
      pOut[i] = MM_COLOR(0x0D, 0x0B, 0x08);
   }

   //
   // 小地图铺满整幅副屏（比例跟副屏一致），四周只留很窄的一圈边
   //
   iRef = (W < H) ? W : H;
   iMargin = iRef / 80;
   if (iMargin < 2) iMargin = 2;
   iOutW = W - iMargin * 2;
   iOutH = H - iMargin * 2;
   ox = iMargin;
   oy = iMargin;

   s_clipX0 = ox;
   s_clipY0 = oy;
   s_clipX1 = ox + iOutW;
   s_clipY1 = oy + iOutH;

   //
   // 视野：宽是缩放档的世界宽度，高按副屏比例算；以主角为中心，夹到底图范围内
   //
   iPlayerX = PAL_X(gpGlobals->viewport) + PAL_X(gpGlobals->partyoffset);
   iPlayerY = PAL_Y(gpGlobals->viewport) + PAL_Y(gpGlobals->partyoffset);

   dScale = (double)iOutW / (double)s_rgZoomWorldWidths[g_mm.iZoom];
   if ((double)iOutH / dScale > MM_BUF)
   {
      dScale = (double)iOutH / (double)MM_BUF;   // 竖屏副屏：整张图的高度放不下，按高度缩
   }
   iViewW = (int)(iOutW / dScale);
   iViewH = (int)(iOutH / dScale);
   if (iViewW > MM_BUF) iViewW = MM_BUF;
   if (iViewH > MM_BUF) iViewH = MM_BUF;

   iViewX = iPlayerX - iViewW / 2;
   iViewY = iPlayerY - iViewH / 2;
   if (iViewX < 0) iViewX = 0;
   if (iViewY < 0) iViewY = 0;
   if (iViewX > MM_BUF - iViewW) iViewX = MM_BUF - iViewW;
   if (iViewY > MM_BUF - iViewH) iViewY = MM_BUF - iViewH;

   //
   // 底图双线性采样：先按列、按行算好缩略图坐标
   //
   pIX0 = (int *)SDL_malloc(sizeof(int) * (iOutW + iOutH) * 2 + sizeof(float) * (iOutW + iOutH));
   if (pIX0 == NULL)
   {
      return;
   }
   pIX1 = pIX0 + iOutW;
   pIY0 = pIX1 + iOutW;
   pIY1 = pIY0 + iOutH;
   pFX = (float *)(pIY1 + iOutH);
   pFY = pFX + iOutW;

   for (px = 0; px < iOutW; px++)
   {
      double dBase = (iViewX + (px + 0.5) / dScale) * MM_BASE / MM_BUF;

      if (dBase < 0) dBase = 0;
      if (dBase > MM_BASE - 1) dBase = MM_BASE - 1;
      pIX0[px] = (int)dBase;
      pIX1[px] = (pIX0[px] + 1 < MM_BASE) ? pIX0[px] + 1 : pIX0[px];
      pFX[px] = (float)(dBase - pIX0[px]);
   }
   for (py = 0; py < iOutH; py++)
   {
      double dBase = (iViewY + (py + 0.5) / dScale) * MM_BASE / MM_BUF;

      if (dBase < 0) dBase = 0;
      if (dBase > MM_BASE - 1) dBase = MM_BASE - 1;
      pIY0[py] = (int)dBase;
      pIY1[py] = (pIY0[py] + 1 < MM_BASE) ? pIY0[py] + 1 : pIY0[py];
      pFY[py] = (float)(dBase - pIY0[py]);
   }

   for (py = 0; py < iOutH; py++)
   {
      Uint32 *pRow = pOut + (oy + py) * W + ox;
      const Uint32 *pRow0 = g_mm.pBase + pIY0[py] * MM_BASE;
      const Uint32 *pRow1 = g_mm.pBase + pIY1[py] * MM_BASE;
      float fy = pFY[py], fy0 = 1.0f - fy;

      for (px = 0; px < iOutW; px++)
      {
         Uint32 c00 = pRow0[pIX0[px]], c01 = pRow0[pIX1[px]];
         Uint32 c10 = pRow1[pIX0[px]], c11 = pRow1[pIX1[px]];
         float  fx = pFX[px], fx0 = 1.0f - fx;
         float  w00 = fx0 * fy0, w01 = fx * fy0, w10 = fx0 * fy, w11 = fx * fy;
         int    r, g, b;

         r = (int)(((c00 >> 16) & 0xFF) * w00 + ((c01 >> 16) & 0xFF) * w01 +
            ((c10 >> 16) & 0xFF) * w10 + ((c11 >> 16) & 0xFF) * w11 + 0.5f);
         g = (int)(((c00 >> 8) & 0xFF) * w00 + ((c01 >> 8) & 0xFF) * w01 +
            ((c10 >> 8) & 0xFF) * w10 + ((c11 >> 8) & 0xFF) * w11 + 0.5f);
         b = (int)((c00 & 0xFF) * w00 + (c01 & 0xFF) * w01 +
            (c10 & 0xFF) * w10 + (c11 & 0xFF) * w11 + 0.5f);

         pRow[px] = MM_COLOR(r, g, b);
      }
   }

   SDL_free(pIX0);

   //
   // 可视范围白框
   //
   dBoxX = ox + (PAL_X(gpGlobals->viewport) - iViewX) * dScale;
   dBoxY = oy + (PAL_Y(gpGlobals->viewport) - iViewY) * dScale;
   dBoxW = MM_VIEW_W * dScale;
   dBoxH = MM_VIEW_H * dScale;
   {
      int iLine = (int)(iRef * 0.008 + 0.5);

      if (iLine < 1) iLine = 1;
      MM_FrameRect((int)dBoxX, (int)dBoxY, (int)(dBoxW + 0.5), (int)(dBoxH + 0.5), iLine,
         MM_COLOR(0xFF, 0xFF, 0xFF));
   }

   //
   // 定位点：宝物点、NPC 点（各自可关），主角点恒画
   //
   MM_CollectPoints();

   {
      double rItem = iRef * 0.010, rNpc = iRef * 0.009, rPlayer = iRef * 0.014;

      if (rItem < 1.5) rItem = 1.5;
      if (rNpc < 1.4) rNpc = 1.4;
      if (rPlayer < 2.0) rPlayer = 2.0;

      if (g_mm.fShowItems)
      {
         for (i = 0; i < s_nItem; i++)
         {
            MM_Dot(ox + (s_rgItem[i].x - iViewX) * dScale, oy + (s_rgItem[i].y - iViewY) * dScale,
               rItem, MM_COLOR(0xF0, 0xC0, 0x40), MM_COLOR(0x6E, 0x52, 0x10));
         }
      }

      if (g_mm.fShowNpc)
      {
         for (i = 0; i < s_nNpc; i++)
         {
            MM_Dot(ox + (s_rgNpc[i].x - iViewX) * dScale, oy + (s_rgNpc[i].y - iViewY) * dScale,
               rNpc, MM_COLOR(0x5F, 0xD0, 0xE0), MM_COLOR(0x13, 0x48, 0x4F));
         }
      }

      MM_Dot(ox + (iPlayerX - iViewX) * dScale, oy + (iPlayerY - iViewY) * dScale,
         rPlayer, MM_COLOR(0xFF, 0xFF, 0xFF), MM_COLOR(0xA0, 0x1E, 0x1E));
   }

   //
   // 右上角一列按钮：放大、缩小、NPC 点、宝物点
   //
   iBtnSize = iRef / 14;
   if (iBtnSize < 32) iBtnSize = 32;
   if (iBtnSize > 84) iBtnSize = 84;
   iBtnGap = iBtnSize / 5;
   iBtnX = ox + iOutW - iBtnSize - iBtnGap;
   iBtnY = oy + iBtnGap;

   for (i = 0; i < MM_BTN_COUNT; i++)
   {
      SDL_Rect *pBtn = &g_mm.rgBtn[i];
      int       cx = iBtnX + iBtnSize / 2;
      int       cy = iBtnY + i * (iBtnSize + iBtnGap) + iBtnSize / 2;
      int       iBar = iBtnSize / 8;      // 图标都按按钮尺寸取比例，跟着一起缩
      int       iLen = iBtnSize / 3;
      int       iFrame = iBtnSize / 38;

      if (iBar < 2) iBar = 2;
      if (iLen < 6) iLen = 6;
      if (iFrame < 1) iFrame = 1;

      pBtn->x = iBtnX;
      pBtn->y = iBtnY + i * (iBtnSize + iBtnGap);
      pBtn->w = iBtnSize;
      pBtn->h = iBtnSize;

      MM_FillRect(pBtn->x, pBtn->y, pBtn->w, pBtn->h, MM_COLOR(0x10, 0x0E, 0x0B));
      MM_FrameRect(pBtn->x, pBtn->y, pBtn->w, pBtn->h, iFrame, MM_COLOR(0xC8, 0xA8, 0x6A));

      switch (i)
      {
      case MM_BTN_ZOOM_IN:
         MM_FillRect(cx - iLen, cy - iBar / 2, iLen * 2, iBar, MM_COLOR(0xE8, 0xD8, 0xB0));
         MM_FillRect(cx - iBar / 2, cy - iLen, iBar, iLen * 2, MM_COLOR(0xE8, 0xD8, 0xB0));
         break;

      case MM_BTN_ZOOM_OUT:
         MM_FillRect(cx - iLen, cy - iBar / 2, iLen * 2, iBar, MM_COLOR(0xE8, 0xD8, 0xB0));
         break;

      case MM_BTN_NPC:
      case MM_BTN_ITEMS:
      {
         BOOL   fOn = (i == MM_BTN_NPC) ? g_mm.fShowNpc : g_mm.fShowItems;
         Uint32 rgbaFill = (i == MM_BTN_NPC) ? MM_COLOR(0x5F, 0xD0, 0xE0) : MM_COLOR(0xF0, 0xC0, 0x40);
         Uint32 rgbaEdge = (i == MM_BTN_NPC) ? MM_COLOR(0x13, 0x48, 0x4F) : MM_COLOR(0x6E, 0x52, 0x10);
         double r = iBtnSize * 0.24;

         if (fOn)
         {
            MM_Dot(cx, cy, r, rgbaFill, rgbaEdge);
         }
         else
         {
            //
            // 关着：只留一圈暗边，再画一道斜杠
            //
            MM_Dot(cx, cy, r, MM_COLOR(0x2A, 0x26, 0x20), MM_COLOR(0x5A, 0x52, 0x44));
            MM_FillRect(cx - iLen, cy - iBar / 2, iLen * 2, iBar, MM_COLOR(0x8A, 0x80, 0x6C));
         }
         break;
      }

      default:
         break;
      }
   }

   //
   // 左上角：金钱（只有数字，不加底框）
   //
   {
      char szCash[16];
      int  iGlyphH = 0, iScale;

      if (PAL_GetGlyphMask((uint16_t)'0', NULL, NULL, &iGlyphH, NULL, NULL) && iGlyphH > 0)
      {
         snprintf(szCash, sizeof(szCash), "%u", (unsigned)gpGlobals->dwCash);

         iScale = (iRef / 20 + iGlyphH / 2) / iGlyphH;
         if (iScale < 1) iScale = 1;
         if (iScale > 8) iScale = 8;

         MM_DrawText(ox + iBtnGap, oy + iBtnGap, iScale, szCash,
            MM_COLOR(0xF0, 0xC0, 0x40), MM_COLOR(0x40, 0x2C, 0x08));
      }
   }
}

//
// 开副屏。进了主游戏才占副屏（标题画面不占）；没开成隔一阵再试。
//
static BOOL
MM_EnsureOpen(
   VOID
)
{
   Uint64 qwNow;
   int    iWidth, iHeight;

   if (g_mm.fOpen)
   {
      return TRUE;
   }
   if (gpGlobals == NULL || !gpGlobals->fInMainGame)
   {
      return FALSE;
   }

   qwNow = SDL_GetTicks();
   if (qwNow < g_mm.qwNextRetry)
   {
      return FALSE;
   }
   g_mm.qwNextRetry = qwNow + MM_RETRY_MS;

   if (!MM_PlatSize(&iWidth, &iHeight) || iWidth < 64 || iHeight < 64)
   {
      return FALSE;
   }

   g_mm.pOut = (Uint32 *)SDL_malloc((size_t)iWidth * iHeight * sizeof(Uint32));
   if (g_mm.pOut == NULL)
   {
      return FALSE;
   }
   g_mm.iOutW = iWidth;
   g_mm.iOutH = iHeight;

   if (!MM_PlatOpen(iWidth, iHeight, g_mm.pOut))
   {
      SDL_free(g_mm.pOut);
      g_mm.pOut = NULL;
      return FALSE;
   }

   g_mm.fOpen = TRUE;
   g_mm.qwNextRender = 0;
   s_fShown = FALSE;
   s_fBlank = FALSE;
   return TRUE;
}

static VOID
MM_Tap(
   int            x,
   int            y
)
{
   int i;

   if (!s_fShown)
   {
      return;
   }

   for (i = 0; i < MM_BTN_COUNT; i++)
   {
      SDL_Rect *pBtn = &g_mm.rgBtn[i];

      if (x < pBtn->x || x >= pBtn->x + pBtn->w || y < pBtn->y || y >= pBtn->y + pBtn->h)
      {
         continue;
      }

      switch (i)
      {
      case MM_BTN_ZOOM_IN:
         if (g_mm.iZoom < MM_ZOOM_COUNT - 1) g_mm.iZoom++;
         break;

      case MM_BTN_ZOOM_OUT:
         if (g_mm.iZoom > 0) g_mm.iZoom--;
         break;

      case MM_BTN_NPC:
         g_mm.fShowNpc = !g_mm.fShowNpc;
         break;

      case MM_BTN_ITEMS:
         g_mm.fShowItems = !g_mm.fShowItems;
         break;

      default:
         break;
      }

      g_mm.qwNextRender = 0;
      return;
   }
}

VOID
MINIMAP_Frame(
   VOID
)
{
   LPCPALMAP      lpMap;
   Uint64         qwNow;
   int            i, n;
   int            rgXY[16];

   MM_EnsureInit();

   if (gpGlobals == NULL)
   {
      return;
   }

   qwNow = SDL_GetTicks();
   s_qwLastWalk = qwNow;      // 能走到这一帧：角色可以走
   s_qwHoldUntil = 0;         // 回到走路了，「得到东西」的保留期结束

   if (!MM_EnsureOpen())
   {
      return;
   }

   //
   // 副屏上的点按
   //
   n = MM_PlatPollTaps(rgXY, 8);
   for (i = 0; i < n; i++)
   {
      MM_Tap(rgXY[i * 2], rgXY[i * 2 + 1]);
   }

   lpMap = PAL_GetCurrentMap();
   if (lpMap == NULL)
   {
      return;
   }

   if (lpMap->iMapNum != g_mm.iIdxMap)
   {
      MM_BuildIndex(lpMap);
   }

   if (!g_mm.fBaseValid)
   {
      MM_BuildBase();
   }
   else if (qwNow >= g_mm.qwBaseTime + MM_PALETTE_MS)
   {
      SDL_Color *pPal = VIDEO_GetPalette();

      if (pPal != NULL && memcmp(pPal, g_mm.rgPal, sizeof(g_mm.rgPal)) != 0)
      {
         MM_BuildBase();
      }
      else
      {
         g_mm.qwBaseTime = qwNow;
      }
   }

   if (!g_mm.fBaseValid)
   {
      return;
   }

   if (qwNow < g_mm.qwNextRender)
   {
      return;
   }
   g_mm.qwNextRender = qwNow + MM_FRAME_MS;

   MM_Render();
   MM_PlatPresent();
   s_fShown = TRUE;
   s_fBlank = FALSE;
}

VOID
MINIMAP_Tick(
   VOID
)
{
   int i;

   MM_EnsureInit();

   if (!MM_EnsureOpen())
   {
      return;
   }

   if (s_fShown && SDL_GetTicks() - s_qwLastWalk <= MM_WALK_TIMEOUT_MS)
   {
      return;
   }

   //
   // 得到物品 / 金钱 / 法术后弹出的提示：脚本停在这儿等按键，没有行走帧。小地图先留着，
   // 除非这中间进了战斗、离开了游戏或者换了场景（那张图已经不是当前场景的了）。
   // 之前已经黑掉了的（比如开箱子的动画超过 400 毫秒）重新画一帧推上去。
   //
   if (SDL_GetTicks() < s_qwHoldUntil && gpGlobals != NULL &&
      gpGlobals->fInMainGame && !gpGlobals->fInBattle)
   {
      LPCPALMAP lpMap = PAL_GetCurrentMap();

      if (lpMap != NULL && lpMap->iMapNum == g_mm.iIdxMap && g_mm.fBaseValid)
      {
         if (!s_fShown)
         {
            MM_Render();
            MM_PlatPresent();
            s_fShown = TRUE;
            s_fBlank = FALSE;
         }
         return;
      }
   }

   //
   // 过场、对话、菜单、战斗、切场景：还没轮到玩家行动（或已经不能走），副屏铺黑屏
   //
   s_fShown = FALSE;
   if (s_fBlank)
   {
      return;
   }

   for (i = 0; i < g_mm.iOutW * g_mm.iOutH; i++)
   {
      g_mm.pOut[i] = MM_COLOR(0x0D, 0x0B, 0x08);
   }
   MM_PlatPresent();
   s_fBlank = TRUE;
}

VOID
MINIMAP_Hold(
   VOID
)
{
   MM_EnsureInit();

   s_qwHoldUntil = SDL_GetTicks() + MM_HOLD_MS;
}

VOID
MINIMAP_NoteTrigger(
   WORD           wEventObjectID
)
{
   MM_EnsureInit();

   if (gpGlobals == NULL || gpGlobals->g.lprgEventObject == NULL ||
      wEventObjectID == 0 || wEventObjectID > gpGlobals->g.nEventObject)
   {
      return;
   }

   //
   // 给东西的对象（宝物点）：开箱子到弹提示这一整段都不让副屏黑掉
   //
   if (MM_Classify(gpGlobals->g.lprgEventObject[wEventObjectID - 1].wTriggerScript) == MM_KIND_ITEM)
   {
      s_qwHoldUntil = SDL_GetTicks() + MM_HOLD_MS;
   }
}

VOID
MINIMAP_Tap(
   int            x,
   int            y
)
{
   MM_EnsureInit();

   if (g_mm.fOpen)
   {
      MM_Tap(x, y);
   }
}

BOOL
MINIMAP_Key(
   int            iKeycode
)
{
   MM_EnsureInit();

   if (!g_mm.fOpen)
   {
      return FALSE;
   }

   switch (iKeycode)
   {
   case SDLK_N:
      g_mm.fShowNpc = !g_mm.fShowNpc;
      break;

   case SDLK_I:
      g_mm.fShowItems = !g_mm.fShowItems;
      break;

   case SDLK_EQUALS:
   case SDLK_PLUS:
   case SDLK_KP_PLUS:
      if (g_mm.iZoom < MM_ZOOM_COUNT - 1) g_mm.iZoom++;
      break;

   case SDLK_MINUS:
   case SDLK_KP_MINUS:
      if (g_mm.iZoom > 0) g_mm.iZoom--;
      break;

   default:
      return FALSE;
   }

   g_mm.qwNextRender = 0;
   return TRUE;
}

BOOL
MINIMAP_Active(
   VOID
)
{
   MM_EnsureInit();
   return g_mm.fOpen;
}
