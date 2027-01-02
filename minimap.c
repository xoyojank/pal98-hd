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
// 角色在动的时候显示地图：MINIMAP_Frame（玩家自己走）/ MINIMAP_ScriptMove（脚本带着走）每次记下时刻，
// MINIMAP_Tick 发现太久没有新的移动帧就清掉。
// 进了游戏但还没轮到玩家行动（过场、对话）时，副屏先铺一张黑屏，等有移动帧再画地图。
//
static Uint64    s_qwLastWalk;
static BOOL      s_fShown;      // 副屏上现在是地图
static BOOL      s_fBlank;      // 副屏上现在是黑屏

//
// 得到物品 / 金钱 / 法术后的提示、切场景（楼梯 / 传送门）：脚本停在那儿等按键或者正在换图，
// 没有移动帧，小地图先留着（见 MINIMAP_Hold）
//
#define MM_HOLD_MS         15000
static Uint64    s_qwHoldUntil;

//
// 商店：副屏显示当前选中的道具（见 MINIMAP_ShopItem）
//
static BOOL      s_fShop, s_fShopDrawn, s_fShopSell;
static WORD      s_wShopItem;
static Uint64    s_qwShopNext;

//
// 战斗：副屏显示全队的 buff / debuff 和法术快捷按钮（见 MM_RenderBattle）
//
static BOOL      s_fBattleDrawn;
static Uint64    s_qwBattleNext;

#define MM_BATTLE_MAX_BTN 64
typedef struct
{
   int   x, y, w, h;      // 副屏位图坐标
   int   iParty;          // 队伍里的第几个人
   WORD  wMagic;          // 法术对象 ID
} MM_BATTLE_BTN;

static MM_BATTLE_BTN s_rgBattleBtn[MM_BATTLE_MAX_BTN];
static int           s_nBattleBtn;

#define MM_BATTLE_MAX_PAGE_BTN 8
typedef struct
{
   int   x, y, w, h;      // 副屏位图坐标
   int   iParty;          // 队伍里的第几个人
   int   iDelta;          // 翻页方向：-1 上一页，+1 下一页
} MM_BATTLE_PAGE_BTN;

static MM_BATTLE_PAGE_BTN s_rgBattlePageBtn[MM_BATTLE_MAX_PAGE_BTN];
static int                s_nBattlePageBtn;
static int                s_rgiBattleSpellPage[MAX_PLAYERS_IN_PARTY];   // 每个角色当前显示的法术页

static BOOL          s_fMagicReq;
static int           s_iMagicReqParty;
static WORD          s_wMagicReq;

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

   //
   // 缩放档位、蓝点 / 黄点开关沿用上次设置（存在配置文件里，不进存档）
   //
   g_mm.iZoom = gConfig.iMinimapZoom;
   if (g_mm.iZoom < 0)
   {
      g_mm.iZoom = 0;
   }
   if (g_mm.iZoom >= MM_ZOOM_COUNT)
   {
      g_mm.iZoom = MM_ZOOM_COUNT - 1;
   }
   g_mm.fShowNpc = gConfig.fMinimapShowNpc;
   g_mm.fShowItems = gConfig.fMinimapShowItems;      // 默认不显示，按按钮或 I 键再开
}

//
// 更改缩放 / 点开关后写回配置文件（sdlpal.cfg），下次启动生效
//
static VOID
MM_SaveSettings(
   VOID
)
{
   PAL_SetConfigBoolean(PALCFG_MINIMAPSHOWNPC, g_mm.fShowNpc);
   PAL_SetConfigBoolean(PALCFG_MINIMAPSHOWITEMS, g_mm.fShowItems);
   PAL_SetConfigInteger(PALCFG_MINIMAPZOOM, g_mm.iZoom);
   PAL_SaveConfig();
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
// 索引图 + 场景目标调色板 -> 缩略底图（面积平均）。
// 不用 VIDEO_GetPalette()：过场景淡出 / 淡入时当前调色板是全黑或半暗的，
// 换图后头一帧就建底图会把整张小地图画成黑的（下楼梯时副屏黑屏）。
//
static VOID
MM_BuildBase(
   VOID
)
{
   SDL_Color *pPal = NULL;
   int        bx, by, x, y;

   if (gpGlobals != NULL)
   {
      pPal = PAL_GetPalette(gpGlobals->wNumPalette, gpGlobals->fNightPalette);
   }
   if (pPal == NULL)
   {
      pPal = VIDEO_GetPalette();
   }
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
      // 和场景绘制同一套可见性：隐藏、负状态、消失计时中都不画；
      // 没有触发脚本或触发方式为「无」的是纯装饰 / 自动动画对象（如滴水），
      // 玩家点不了也用不了，不算 NPC 蓝点（跟 PAL_ClickMoveCanTouch / 点选判定一致）
      //
      if (p->sState == kObjStateHidden || p->sState < 0 || p->sVanishTime > 0 ||
         p->wTriggerScript == 0 || p->wTriggerMode == kTriggerNone)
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
      else if (p->wSpriteNum == 10 || p->wSpriteNum == 389)
      {
         //
         // 宝箱（MGO 第 10 / 389 号精灵，整张图里只有宝箱用这两张图）：
         // 打开后触发脚本会被换成「一个空箱子」的提示脚本，不再给东西，
         // 所以这里既不标宝物金点，也不算 NPC 蓝点
         //
         continue;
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

//
// 一行 ASCII 文字的宽度（像素）；字间距固定 1 个字形像素
//
static int
MM_TextWidth(
   const char    *psz,
   int            iScale
)
{
   int w = 0, gw, gh;

   for (; *psz != '\0'; psz++)
   {
      if (!PAL_GetGlyphMask((uint16_t)(unsigned char)*psz, NULL, &gw, &gh, NULL, NULL))
      {
         continue;
      }
      w += (gw + 1) * iScale;
   }

   return (w > 0) ? w - iScale : 0;
}

//
// 宽字符文字（道具名、说明）：同样用游戏自己的字形，按整数倍放大
//
static int
MM_GlyphAdvance(
   WCHAR          wChar,
   int            iScale
)
{
   int gw = 0, gh = 0;

   if (!PAL_GetGlyphMask((uint16_t)wChar, NULL, &gw, &gh, NULL, NULL))
   {
      return 0;
   }

   return (gw + 1) * iScale;
}

static int
MM_TextWidthW(
   LPCWSTR        psz,
   int            iScale
)
{
   int w = 0, last = 0;

   for (; *psz != L'\0'; psz++)
   {
      int a = MM_GlyphAdvance(*psz, iScale);

      if (a == 0)
      {
         continue;
      }
      w += a;
      last = a;
   }

   return (w > 0) ? w - iScale : 0;
}

static VOID
MM_DrawTextW(
   LPCWSTR        psz,
   int            x,
   int            y,
   int            iScale,
   Uint32         rgba,
   Uint32         rgbaShadow
)
{
   BYTE rgMask[16 * 16];
   int  gw, gh, gox, goy;

   for (; *psz != L'\0'; psz++)
   {
      if (!PAL_GetGlyphMask((uint16_t)*psz, rgMask, &gw, &gh, &gox, &goy))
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

//
// 多行文字：' * ' 强制换行，超过 iMaxW 也换行。返回画了几行。
//
static int
MM_DrawWrappedTextW(
   LPCWSTR        psz,
   int            x,
   int            y,
   int            iScale,
   int            iMaxW,
   int            iLineH,
   int            iMaxLines,
   Uint32         rgba,
   Uint32         rgbaShadow
)
{
   BYTE rgMask[16 * 16];
   int  nLines = 0;

   while (*psz != L'\0' && nLines < iMaxLines)
   {
      int gw, gh, gox, goy, w = 0, nChars = 0;

      while (*psz != L'\0' && *psz != L'*')
      {
         int a = MM_GlyphAdvance(*psz, iScale);

         if (a == 0)
         {
            psz++;
            continue;
         }
         if (nChars > 0 && w + a - iScale > iMaxW)
         {
            break;
         }

         if (PAL_GetGlyphMask((uint16_t)*psz, rgMask, &gw, &gh, &gox, &goy))
         {
            if (rgbaShadow != 0)
            {
               MM_DrawGlyph(x + w + (gox + 1) * iScale, y + (goy + 1) * iScale, iScale, rgMask, gw, gh, rgbaShadow);
            }
            MM_DrawGlyph(x + w + gox * iScale, y + goy * iScale, iScale, rgMask, gw, gh, rgba);
         }

         w += a;
         nChars++;
         psz++;
      }

      if (*psz == L'*')
      {
         psz++;
      }

      y += iLineH;
      nLines++;
   }

   return nLines;
}

//
// RLE 位图（道具图标）按整数倍放大直接画进副屏位图，透明处跳过
//
static VOID
MM_DrawRLE(
   const BYTE    *p,
   int            x,
   int            y,
   int            iScale
)
{
   SDL_Color *pPal = VIDEO_GetPalette();
   int        iWidth, iHeight, iLen, i, iSrcX, iCurY, j;
   BYTE       T;

   if (p == NULL || pPal == NULL)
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

   if (iWidth <= 0 || iHeight <= 0 || iWidth > 512 || iHeight > 512)
   {
      return;
   }

   iLen = iWidth * iHeight;
   iSrcX = 0;
   iCurY = 0;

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
            iCurY++;
         }
      }
      else
      {
         for (j = 0; j < T; j++)
         {
            BYTE idx = p[j];

            MM_FillRect(x + iSrcX * iScale, y + iCurY * iScale, iScale, iScale,
               MM_COLOR(pPal[idx].r, pPal[idx].g, pPal[idx].b));

            if (++iSrcX >= iWidth)
            {
               iSrcX -= iWidth;
               iCurY++;
            }
         }
         p += T;
         i += T;
      }
   }
}

//
// SDL 表面（RGBA32，高清道具图）缩放后混进副屏位图
//
static VOID
MM_DrawSurface(
   SDL_Surface   *p,
   int            x,
   int            y,
   int            w,
   int            h
)
{
   const Uint32 *pPx;
   int           iPitch, i, j;

   if (p == NULL || p->pixels == NULL || p->w <= 0 || p->h <= 0 || w <= 0 || h <= 0)
   {
      return;
   }

   pPx = (const Uint32 *)p->pixels;
   iPitch = p->pitch / 4;

   for (j = 0; j < h; j++)
   {
      int sy = j * p->h / h;
      int yy = y + j;

      if (yy < s_clipY0 || yy >= s_clipY1)
      {
         continue;
      }

      for (i = 0; i < w; i++)
      {
         int    sx = i * p->w / w;
         int    xx = x + i;
         Uint32 px, a, r, g, b, dst;

         if (xx < s_clipX0 || xx >= s_clipX1)
         {
            continue;
         }

         px = pPx[sy * iPitch + sx];          // SDL_PIXELFORMAT_RGBA32：小端读出来是 0xAABBGGRR
         a = (px >> 24) & 0xFF;
         if (a == 0)
         {
            continue;
         }
         r = px & 0xFF;
         g = (px >> 8) & 0xFF;
         b = (px >> 16) & 0xFF;

         dst = g_mm.pOut[yy * g_mm.iOutW + xx];
         if (a == 0xFF)
         {
            g_mm.pOut[yy * g_mm.iOutW + xx] = MM_COLOR(r, g, b);
         }
         else
         {
            Uint32 dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF;

            r = (r * a + dr * (255 - a)) / 255;
            g = (g * a + dg * (255 - a)) / 255;
            b = (b * a + db * (255 - a)) / 255;
            g_mm.pOut[yy * g_mm.iOutW + xx] = MM_COLOR(r, g, b);
         }
      }
   }
}

//
// 装备对比：把道具临时装到每个队员身上跑一遍装备效果，记下攻击 / 防御 / 仙术 / 身法的变化
//
#define MM_CMP_STATS 4

typedef struct
{
   BOOL  fCan;                     // 这个角色能装
   int   rgDelta[MM_CMP_STATS];    // 攻击、防御、仙术、身法的变化
} MM_EQUIP_CMP;

static MM_EQUIP_CMP s_rgCmp[MAX_PLAYER_ROLES];
static int          s_nCmp;
static WORD         s_wCmpItem;    // 已经算过对比的道具（0 = 没算过）

//
// 道具装到哪个部位：扫装备脚本里的 0x0018（装上道具），operand[0] - 0x0B 就是部位
//
static BOOL
MM_ItemEquipPart(
   WORD           wObject,
   int           *piPart
)
{
   WORD w = gpGlobals->g.rgObject[wObject].item.wScriptOnEquip;
   int  i;

   for (i = 0; w != 0 && i < MM_SCRIPT_LIMIT && w < gpGlobals->g.nScriptEntry; i++)
   {
      LPSCRIPTENTRY p = &(gpGlobals->g.lprgScriptEntry[w]);

      if (p->wOperation == 0x0018)
      {
         int iPart = (int)p->rgwOperand[0] - 0x0B;

         if (iPart >= 0 && iPart <= MAX_PLAYER_EQUIPMENTS)
         {
            *piPart = iPart;
            return TRUE;
         }
         return FALSE;
      }

      if (p->wOperation == 0x0000)
      {
         break;
      }
      w++;
   }

   return FALSE;
}

static VOID
MM_ComputeEquipCmp(
   WORD           wObject
)
{
   int  iPart = -1, i, j;
   WORD rgSavedScript[MAX_OBJECTS];

   s_nCmp = 0;
   s_wCmpItem = wObject;

   if (gpGlobals == NULL || wObject == 0 || wObject >= MAX_OBJECTS)
   {
      return;
   }
   if (!(gpGlobals->g.rgObject[wObject].item.wFlags & kItemFlagEquipable))
   {
      return;
   }
   if (!MM_ItemEquipPart(wObject, &iPart))
   {
      return;
   }

   //
   // PAL_UpdateEquipments 会把每件装备的脚本入口存回去，跑完还原，免得「只跑一次」的脚本被推进
   //
   for (i = 0; i < MAX_OBJECTS; i++)
   {
      rgSavedScript[i] = gpGlobals->g.rgObject[i].item.wScriptOnEquip;
   }

   for (j = 0; j <= gpGlobals->wMaxPartyMemberIndex && j < MAX_PLAYER_ROLES; j++)
   {
      WORD          wRole = gpGlobals->rgParty[j].wPlayerRole;
      MM_EQUIP_CMP *p = &s_rgCmp[s_nCmp];
      WORD          wOld;
      WORD          rg0[MM_CMP_STATS], rg1[MM_CMP_STATS];

      p->fCan = (gpGlobals->g.rgObject[wObject].item.wFlags &
         (kItemFlagEquipableByPlayerRole_First << wRole)) != 0;
      for (i = 0; i < MM_CMP_STATS; i++)
      {
         p->rgDelta[i] = 0;
      }

      if (p->fCan)
      {
         wOld = gpGlobals->g.PlayerRoles.rgwEquipment[iPart][wRole];
         rg0[0] = PAL_GetPlayerAttackStrength(wRole);
         rg0[1] = PAL_GetPlayerDefense(wRole);
         rg0[2] = PAL_GetPlayerMagicStrength(wRole);
         rg0[3] = PAL_GetPlayerDexterity(wRole);

         //
         // 临时装上：槽位先填好，脚本里的 0x0018 看到「已经装着它」就不会动背包
         //
         gpGlobals->g.PlayerRoles.rgwEquipment[iPart][wRole] = wObject;
         PAL_UpdateEquipments();

         rg1[0] = PAL_GetPlayerAttackStrength(wRole);
         rg1[1] = PAL_GetPlayerDefense(wRole);
         rg1[2] = PAL_GetPlayerMagicStrength(wRole);
         rg1[3] = PAL_GetPlayerDexterity(wRole);

         for (i = 0; i < MM_CMP_STATS; i++)
         {
            p->rgDelta[i] = (int)rg1[i] - (int)rg0[i];
         }

         gpGlobals->g.PlayerRoles.rgwEquipment[iPart][wRole] = wOld;
         PAL_UpdateEquipments();
      }

      s_nCmp++;
   }

   for (i = 0; i < MAX_OBJECTS; i++)
   {
      gpGlobals->g.rgObject[i].item.wScriptOnEquip = rgSavedScript[i];
   }
}

//
// 从 SDL 表面（RGBA32）的一块源区域取样画到副屏位图，双线性；fFlipX / fFlipY 镜像取样（平铺时用来消除接缝）
//
static VOID
MM_DrawSurfaceRect(
   SDL_Surface   *p,
   int            sx,
   int            sy,
   int            sw,
   int            sh,
   int            dx,
   int            dy,
   int            dw,
   int            dh,
   BOOL           fFlipX,
   BOOL           fFlipY
)
{
   const Uint32 *pPx;
   int           iPitch, i, j;

   if (p == NULL || p->pixels == NULL || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
   {
      return;
   }
   if (sx < 0 || sy < 0 || sx + sw > p->w || sy + sh > p->h)
   {
      return;
   }

   pPx = (const Uint32 *)p->pixels;
   iPitch = p->pitch / 4;

   for (j = 0; j < dh; j++)
   {
      double v = ((j + 0.5) * sh) / dh - 0.5;
      int    yy = dy + j, y0, y1;
      double fy;

      if (yy < s_clipY0 || yy >= s_clipY1)
      {
         continue;
      }
      if (fFlipY)
      {
         v = sh - 1 - v;
      }
      if (v < 0) v = 0;
      if (v > sh - 1) v = sh - 1;
      y0 = (int)v;
      y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
      fy = v - y0;

      for (i = 0; i < dw; i++)
      {
         double u = ((i + 0.5) * sw) / dw - 0.5;
         int    xx = dx + i, x0, x1;
         double fx;
         Uint32 c00, c01, c10, c11, r, g, b, a, dst;
         double fr, fg, fb, fa;

         if (xx < s_clipX0 || xx >= s_clipX1)
         {
            continue;
         }
         if (fFlipX)
         {
            u = sw - 1 - u;
         }
         if (u < 0) u = 0;
         if (u > sw - 1) u = sw - 1;
         x0 = (int)u;
         x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
         fx = u - x0;

         //
         // SDL_PIXELFORMAT_RGBA32：小端读出来是 0xAABBGGRR
         //
         c00 = pPx[(sy + y0) * iPitch + sx + x0];
         c01 = pPx[(sy + y0) * iPitch + sx + x1];
         c10 = pPx[(sy + y1) * iPitch + sx + x0];
         c11 = pPx[(sy + y1) * iPitch + sx + x1];

         fr = ((c00 & 0xFF) * (1 - fx) + (c01 & 0xFF) * fx) * (1 - fy) +
            ((c10 & 0xFF) * (1 - fx) + (c11 & 0xFF) * fx) * fy;
         fg = (((c00 >> 8) & 0xFF) * (1 - fx) + ((c01 >> 8) & 0xFF) * fx) * (1 - fy) +
            (((c10 >> 8) & 0xFF) * (1 - fx) + ((c11 >> 8) & 0xFF) * fx) * fy;
         fb = (((c00 >> 16) & 0xFF) * (1 - fx) + ((c01 >> 16) & 0xFF) * fx) * (1 - fy) +
            (((c10 >> 16) & 0xFF) * (1 - fx) + ((c11 >> 16) & 0xFF) * fx) * fy;
         fa = (((c00 >> 24) & 0xFF) * (1 - fx) + ((c01 >> 24) & 0xFF) * fx) * (1 - fy) +
            (((c10 >> 24) & 0xFF) * (1 - fx) + ((c11 >> 24) & 0xFF) * fx) * fy;

         a = (Uint32)(fa + 0.5);
         if (a == 0)
         {
            continue;
         }
         r = (Uint32)(fr + 0.5);
         g = (Uint32)(fg + 0.5);
         b = (Uint32)(fb + 0.5);

         dst = g_mm.pOut[yy * g_mm.iOutW + xx];
         if (a >= 255)
         {
            g_mm.pOut[yy * g_mm.iOutW + xx] = MM_COLOR(r, g, b);
         }
         else
         {
            Uint32 dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF;

            r = (r * a + dr * (255 - a)) / 255;
            g = (g * a + dg * (255 - a)) / 255;
            b = (b * a + db * (255 - a)) / 255;
            g_mm.pOut[yy * g_mm.iOutW + xx] = MM_COLOR(r, g, b);
         }
      }
   }
}

//
// 羊皮纸面板（ui/panel9.png）：四角缩成 c 像素见方，四边和中间按 dTile 倍**镜像平铺**（不拉伸），
// 这样副屏上的纸纹疏密和主屏的道具列表一致，接缝处也不会有硬边。
//
static VOID
MM_DrawPanel9(
   int            c,
   double         dTile
)
{
   SDL_Surface *p = VIDEO_HD_PanelSource();
   const int    C = 130, E = 300;
   int          W = g_mm.iOutW, H = g_mm.iOutH;
   int          iTileW, iTileH, nX, nY, i, j;

   if (p == NULL)
   {
      return;
   }

   if (c * 2 > W) c = W / 2;
   if (c * 2 > H) c = H / 2;

   iTileW = (int)(E * dTile);
   iTileH = (int)(E * dTile);
   if (iTileW < 1) iTileW = 1;
   if (iTileH < 1) iTileH = 1;

   //
   // 四角
   //
   MM_DrawSurfaceRect(p, 0, 0, C, C, 0, 0, c, c, FALSE, FALSE);
   MM_DrawSurfaceRect(p, C + E, 0, C, C, W - c, 0, c, c, FALSE, FALSE);
   MM_DrawSurfaceRect(p, 0, C + E, C, C, 0, H - c, c, c, FALSE, FALSE);
   MM_DrawSurfaceRect(p, C + E, C + E, C, C, W - c, H - c, c, c, FALSE, FALSE);

   nX = (W - 2 * c + iTileW - 1) / iTileW;
   nY = (H - 2 * c + iTileH - 1) / iTileH;

   for (i = 0; i < nX; i++)
   {
      int dx = c + i * iTileW;
      int dw = W - c - dx;

      if (dw <= 0)
      {
         break;
      }
      if (dw > iTileW) dw = iTileW;

      MM_DrawSurfaceRect(p, C, 0, E, C, dx, 0, dw, c, (i & 1) != 0, FALSE);
      MM_DrawSurfaceRect(p, C, C + E, E, C, dx, H - c, dw, c, (i & 1) != 0, FALSE);
   }

   for (j = 0; j < nY; j++)
   {
      int dy = c + j * iTileH;
      int dh = H - c - dy;

      if (dh <= 0)
      {
         break;
      }
      if (dh > iTileH) dh = iTileH;

      MM_DrawSurfaceRect(p, 0, C, C, E, 0, dy, c, dh, FALSE, (j & 1) != 0);
      MM_DrawSurfaceRect(p, C + E, C, C, E, W - c, dy, c, dh, FALSE, (j & 1) != 0);
   }

   for (j = 0; j < nY; j++)
   {
      int dy = c + j * iTileH;
      int dh = H - c - dy;

      if (dh <= 0)
      {
         break;
      }
      if (dh > iTileH) dh = iTileH;

      for (i = 0; i < nX; i++)
      {
         int dx = c + i * iTileW;
         int dw = W - c - dx;

         if (dw <= 0)
         {
            break;
         }
         if (dw > iTileW) dw = iTileW;

         MM_DrawSurfaceRect(p, C, C, E, E, dx, dy, dw, dh, (i & 1) != 0, (j & 1) != 0);
      }
   }
}

//
// 整幅乘一个颜色再各加一点：主屏那层过了画面调色，同一张面板在主屏上更偏橙、副屏上偏淡，
// 这里把它压回主屏的色调
//
static VOID
MM_TintAll(
   Uint32         rgbaMul,
   int            iAddR,
   int            iAddG,
   int            iAddB
)
{
   int    i, n = g_mm.iOutW * g_mm.iOutH;
   Uint32 tr = (rgbaMul >> 16) & 0xFF, tg = (rgbaMul >> 8) & 0xFF, tb = rgbaMul & 0xFF;

   for (i = 0; i < n; i++)
   {
      Uint32 c = g_mm.pOut[i];
      int    r = (int)(((c >> 16) & 0xFF) * tr / 255) + iAddR;
      int    g = (int)(((c >> 8) & 0xFF) * tg / 255) + iAddG;
      int    b = (int)((c & 0xFF) * tb / 255) + iAddB;

      if (r < 0) r = 0;
      if (r > 255) r = 255;
      if (g < 0) g = 0;
      if (g > 255) g = 255;
      if (b < 0) b = 0;
      if (b > 255) b = 255;

      g_mm.pOut[i] = MM_COLOR(r, g, b);
   }
}

//
// 主屏商店列表用的那种框（gpSpriteUI 的九宫格，风格 1 = 商店列表），按整数倍放大铺开。
// 角块各画一次，上下左右边和中间按块铺。返回角块的边长（像素），给内容留边用。
//
static int
MM_DrawBox(
   int            x,
   int            y,
   int            w,
   int            h,
   int            iStyle,
   int            iScale
)
{
   LPCBITMAPRLE rgBmp[3][3];
   int          i, j, iLeftW, iRightW, iTopH, iBottomH, iMidW, iMidH;
   int          nCols, nRows, iTotalW, iTotalH, bx, by, r, c, xx, yy;

   if (gpSpriteUI == NULL)
   {
      return 0;
   }

   for (i = 0; i < 3; i++)
   {
      for (j = 0; j < 3; j++)
      {
         rgBmp[i][j] = PAL_SpriteGetFrame(gpSpriteUI, i * 3 + j + iStyle * 9);
         if (rgBmp[i][j] == NULL)
         {
            return 0;
         }
      }
   }

   iLeftW = PAL_RLEGetWidth(rgBmp[0][0]) * iScale;
   iRightW = PAL_RLEGetWidth(rgBmp[0][2]) * iScale;
   iTopH = PAL_RLEGetHeight(rgBmp[0][0]) * iScale;
   iBottomH = PAL_RLEGetHeight(rgBmp[2][0]) * iScale;
   iMidW = PAL_RLEGetWidth(rgBmp[1][1]) * iScale;
   iMidH = PAL_RLEGetHeight(rgBmp[1][1]) * iScale;

   if (iMidW <= 0 || iMidH <= 0)
   {
      return 0;
   }

   nCols = (w - iLeftW - iRightW) / iMidW;
   nRows = (h - iTopH - iBottomH) / iMidH;
   if (nCols < 1) nCols = 1;
   if (nRows < 1) nRows = 1;

   iTotalW = iLeftW + nCols * iMidW + iRightW;
   iTotalH = iTopH + nRows * iMidH + iBottomH;
   bx = x + (w - iTotalW) / 2;
   by = y + (h - iTotalH) / 2;

   yy = by;
   for (r = 0; r < nRows + 2; r++)
   {
      int m = (r == 0) ? 0 : ((r == nRows + 1) ? 2 : 1);

      xx = bx;
      for (c = 0; c < nCols + 2; c++)
      {
         int n = (c == 0) ? 0 : ((c == nCols + 1) ? 2 : 1);

         MM_DrawRLE((const BYTE *)rgBmp[m][n], xx, yy, iScale);
         xx += PAL_RLEGetWidth(rgBmp[m][n]) * iScale;
      }
      yy += PAL_RLEGetHeight(rgBmp[m][0]) * iScale;
   }

   return (iLeftW > iTopH) ? iLeftW : iTopH;
}

//
// 量一下这段文字按宽度会占几行（和 MM_DrawWrappedTextW 的断行规则一样）
//
static int
MM_CountWrappedLinesW(
   LPCWSTR        psz,
   int            iScale,
   int            iMaxW
)
{
   int nLines = 0;

   while (*psz != L'\0')
   {
      int w = 0, nChars = 0;

      while (*psz != L'\0' && *psz != L'*')
      {
         int a = MM_GlyphAdvance(*psz, iScale);

         if (a == 0)
         {
            psz++;
            continue;
         }
         if (nChars > 0 && w + a - iScale > iMaxW)
         {
            break;
         }
         w += a;
         nChars++;
         psz++;
      }

      if (*psz == L'*')
      {
         psz++;
      }
      nLines++;
   }

   return nLines;
}

//
// 道具说明：各行连成一段（不按游戏自己的分行 ' * ' 提前断行）。返回长度。
//
static int
MM_BuildItemDesc(
   WCHAR         *pszOut,
   int            nMax,
   WORD           wObject
)
{
   int     nLen = 0, nLines, i, k;
   LPCWSTR rgLines[8];

   pszOut[0] = L'\0';

   for (i = 0; i < 8; i++)
   {
      rgLines[i] = NULL;
   }

   nLines = PAL_CollectDescLines(gpGlobals->g.rgObject[wObject].item.wScriptDesc, rgLines, 8);

   if (nLines > 0)
   {
      for (i = 0; i < nLines && i < 8; i++)
      {
         if (rgLines[i] == NULL)
         {
            continue;
         }
         //
         // 两行都是英文 / 数字时中间补一个空格，免得连在一起
         //
         if (nLen > 0 && rgLines[i][0] < 0x80 && pszOut[nLen - 1] < 0x80 && nLen < nMax - 2)
         {
            pszOut[nLen++] = L' ';
         }
         for (k = 0; rgLines[i][k] != L'\0' && nLen < nMax - 1; k++)
         {
            if (rgLines[i][k] != L'*')
            {
               pszOut[nLen++] = rgLines[i][k];
            }
         }
      }
   }
   else if (gpGlobals->lpObjectDesc != NULL)
   {
      const WCHAR *d = PAL_GetObjectDesc(gpGlobals->lpObjectDesc, wObject);

      if (d != NULL)
      {
         for (k = 0; d[k] != L'\0' && nLen < nMax - 1; k++)
         {
            if (d[k] != L'*')
            {
               pszOut[nLen++] = d[k];
            }
         }
      }
   }

   pszOut[nLen] = L'\0';

   return nLen;
}

//
// 商店：副屏显示当前选中的道具——图标、名称、说明，以及装到每个队员身上各属性的变化
//
static VOID
MM_RenderShop(
   VOID
)
{
   const int W = g_mm.iOutW, H = g_mm.iOutH;
   int       iRef = (W < H) ? W : H;
   int       iMargin = iRef / 20;
   int       iScaleText, iLineH, iMaxW, y, i, iBorder;
   int       iIconTarget, nDescLines, nRows;
   WORD      wObject = s_wShopItem;
   char      szNum[16];
   WCHAR     szDesc[512];
   BOOL      fParchment;      // 用主屏商店列表那种羊皮纸框做底（现代界面时保持深色底）
   Uint32    rgbaText, rgbaTextShadow, rgbaHead, rgbaUp, rgbaDown, rgbaSame;

   if (iMargin < 4)
   {
      iMargin = 4;
   }

   for (i = 0; i < W * H; i++)
   {
      g_mm.pOut[i] = MM_COLOR(0x0D, 0x0B, 0x08);
   }

   s_clipX0 = 0;
   s_clipY0 = 0;
   s_clipX1 = W;
   s_clipY1 = H;

   if (gpGlobals == NULL || wObject == 0 || wObject >= MAX_OBJECTS || gpGlobals->g.rgObject == NULL)
   {
      return;
   }

   //
   // 底：主屏商店列表用的那张高清羊皮纸面板（ui/panel9.png）——四角缩放、四边和中间按主屏的纹理密度
   // 镜像平铺铺满副屏，再按主屏的色调压一下（主屏那层过了画面调色，同一张素材在主屏上更偏橙）。
   // 拿不到面板才退回原版九宫格框，再不行就深色底。
   //
   fParchment = FALSE;
   iBorder = 0;

   if (VIDEO_HD_PanelSource() != NULL)
   {
      MM_DrawPanel9(iRef / 14, 1.6);
      MM_TintAll(MM_COLOR(0xFF, 0xEA, 0xD2), 8, 0, -7);
      fParchment = TRUE;
      iBorder = iRef / 14;
   }

   if (!fParchment)
   {
      int iScaleBox = iRef / 270;

      if (iScaleBox < 2) iScaleBox = 2;
      if (iScaleBox > 8) iScaleBox = 8;

      iBorder = MM_DrawBox(0, 0, W, H, 1, iScaleBox);
      if (iBorder > 0)
      {
         fParchment = TRUE;
      }
   }

   if (iBorder > 0)
   {
      iMargin = iBorder + iRef / 60;
   }

   //
   // 羊皮纸底上用墨色字，深色底上用浅色字
   //
   if (fParchment)
   {
      rgbaText = MM_COLOR(0x2A, 0x20, 0x17);
      rgbaTextShadow = 0;
      rgbaHead = MM_COLOR(0x78, 0x50, 0x28);
      rgbaUp = MM_COLOR(0x1E, 0x78, 0x28);
      rgbaDown = MM_COLOR(0xAA, 0x28, 0x1E);
      rgbaSame = MM_COLOR(0x82, 0x78, 0x69);
   }
   else
   {
      rgbaText = MM_COLOR(0xE8, 0xD8, 0xB0);
      rgbaTextShadow = MM_COLOR(0x20, 0x18, 0x0C);
      rgbaHead = MM_COLOR(0xC8, 0xA8, 0x6A);
      rgbaUp = MM_COLOR(0x7F, 0xE0, 0x7F);
      rgbaDown = MM_COLOR(0xE8, 0x6A, 0x5A);
      rgbaSame = MM_COLOR(0x8A, 0x80, 0x6C);
   }

   iScaleText = iRef / 240;
   if (iScaleText < 1) iScaleText = 1;
   if (iScaleText > 8) iScaleText = 8;

   iMaxW = W - iMargin * 2;

   //
   // 说明文字和装备对比先准备好：布局要按它们的行数算，保证三个人的对比表放得下
   //
   MM_BuildItemDesc(szDesc, (int)(sizeof(szDesc) / sizeof(WCHAR)), wObject);

   if (s_wCmpItem != wObject)
   {
      MM_ComputeEquipCmp(wObject);
   }

   nRows = 0;
   for (i = 0; i < s_nCmp; i++)
   {
      if (s_rgCmp[i].fCan)
      {
         nRows++;
      }
   }

   //
   // 放不下就先缩图标，再缩字号
   //
   iIconTarget = iRef / 3;
   for (;;)
   {
      int iTotal;

      iLineH = 16 * iScaleText + iScaleText * 4;
      nDescLines = MM_CountWrappedLinesW(szDesc, iScaleText, iMaxW);

      iTotal = iIconTarget + iMargin / 2 +
         nDescLines * iLineH + iMargin / 2 +
         ((nRows > 0) ? ((nRows + 1) * iLineH) : 0);

      if (iTotal <= H - iMargin * 2)
      {
         break;
      }
      if (iIconTarget > iRef / 6)
      {
         iIconTarget -= iRef / 30;
         if (iIconTarget < iRef / 6)
         {
            iIconTarget = iRef / 6;
         }
      }
      else if (iScaleText > 2)
      {
         iScaleText--;
      }
      else
      {
         break;
      }
   }

   y = iMargin;

   //
   // 图标：正在用高清包就用高清图，否则用原版位图按调色板上色
   //
   {
      BYTE buf[4096];
      const BYTE *p = buf;
      int iW, iH, iScale, iTarget = iIconTarget;

      if (PAL_MKFReadChunk(buf, sizeof(buf), gpGlobals->g.rgObject[wObject].item.wBitmap,
         gpGlobals->f.fpBALL) > 0)
      {
         SDL_Surface *pHD = VIDEO_HD_PictureForRLE((LPCBITMAPRLE)buf);

         if (p[0] == 0x02 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x00)
         {
            p += 4;
         }
         iW = p[0] | (p[1] << 8);
         iH = p[2] | (p[3] << 8);

         if (pHD != NULL)
         {
            //
            // 高清图：等比缩到目标框里
            //
            int iDrawW = iTarget, iDrawH = iTarget;

            if (pHD->w > 0 && pHD->h > 0)
            {
               if (pHD->w >= pHD->h)
               {
                  iDrawH = iTarget * pHD->h / pHD->w;
               }
               else
               {
                  iDrawW = iTarget * pHD->w / pHD->h;
               }
            }
            if (iDrawW < 1) iDrawW = 1;
            if (iDrawH < 1) iDrawH = 1;

            MM_DrawSurface(pHD, (W - iDrawW) / 2, y, iDrawW, iDrawH);
            y += iDrawH + iMargin / 2;
         }
         else if (iW > 0 && iH > 0 && iW <= 512 && iH <= 512)
         {
            iScale = iTarget / ((iW > iH) ? iW : iH);
            if (iScale < 1) iScale = 1;

            MM_DrawRLE(buf, (W - iW * iScale) / 2, y, iScale);
            y += iH * iScale + iMargin / 2;
         }
      }
   }

   //
   // 说明（前面已经拼好、按宽度量过行数）
   //
   if (szDesc[0] != L'\0')
   {
      y += MM_DrawWrappedTextW(szDesc, iMargin, y, iScaleText, iMaxW, iLineH, 12,
         rgbaText, rgbaTextShadow) * iLineH;
   }

   //
   // 装备对比：每个能装的队员一行，攻击 / 防御 / 仙术 / 身法 各变化多少
   //
   if (s_nCmp > 0)
   {
      static const int rgLabel[MM_CMP_STATS] =
      {
         STATUS_LABEL_ATTACKPOWER, STATUS_LABEL_RESISTANCE, STATUS_LABEL_MAGICPOWER, STATUS_LABEL_DEXTERITY
      };
      int iNameW = 0, iColX0, iColW, iRows = 0, j;

      //
      // 名字占一列，后面四列各放一项属性
      //
      for (j = 0; j < s_nCmp; j++)
      {
         if (s_rgCmp[j].fCan)
         {
            int iW = MM_TextWidthW(PAL_GetWord(gpGlobals->g.PlayerRoles.rgwName[gpGlobals->rgParty[j].wPlayerRole]),
               iScaleText);

            if (iW > iNameW)
            {
               iNameW = iW;
            }
         }
      }

      //
      // 名字和第一列之间多留些空；四个属性列里，标题和数值都靠列的右缘
      //
      iColX0 = iMargin + iNameW + iScaleText * 24;
      iColW = (W - iMargin - iColX0) / MM_CMP_STATS;
      if (iColW < 1)
      {
         iColW = 1;
      }

      y += iMargin / 2;

      //
      // 表头（右对齐）
      //
      for (i = 0; i < MM_CMP_STATS; i++)
      {
         LPCWSTR pszLabel = PAL_GetWord(rgLabel[i]);
         int     iRight = iColX0 + (i + 1) * iColW - iScaleText * 4;

         MM_DrawTextW(pszLabel, iRight - MM_TextWidthW(pszLabel, iScaleText), y, iScaleText, rgbaHead, 0);
      }
      y += iLineH;

      for (j = 0; j < s_nCmp; j++)
      {
         WORD wRole = gpGlobals->rgParty[j].wPlayerRole;

         if (!s_rgCmp[j].fCan)
         {
            continue;      // 这个角色装不了，不列
         }

         MM_DrawTextW(PAL_GetWord(gpGlobals->g.PlayerRoles.rgwName[wRole]), iMargin, y, iScaleText,
            rgbaText, rgbaTextShadow);

         for (i = 0; i < MM_CMP_STATS; i++)
         {
            int    d = s_rgCmp[j].rgDelta[i];
            Uint32 rgba = (d > 0) ? rgbaUp : ((d < 0) ? rgbaDown : rgbaSame);
            int    iRight = iColX0 + (i + 1) * iColW - iScaleText * 4;

            if (d > 0)
            {
               snprintf(szNum, sizeof(szNum), "+%d", d);
            }
            else
            {
               snprintf(szNum, sizeof(szNum), "%d", d);
            }

            //
            // 数值和表头同一列、都靠右缘
            //
            MM_DrawText(iRight - MM_TextWidth(szNum, iScaleText), y, iScaleText, szNum, rgba, rgbaTextShadow);
         }

         y += iLineH;
         iRows++;
      }

      if (iRows == 0)
      {
         MM_DrawTextW(L"队伍里没人能装备", iMargin, y, iScaleText, rgbaSame, 0);
      }
   }
}

//
// 战斗：副屏显示全队的体力 / 真气条（名字右侧，带数值）和 buff / debuff（状态、毒、防御、阵亡）
//
typedef struct
{
   int      iStatus;
   LPCWSTR  pszName;
   BOOL     fBuff;      // TRUE = 增益，FALSE = 减益
} MM_STATUS_NAME;

static const MM_STATUS_NAME s_rgStatusName[] =
{
   { kStatusConfused,   L"混乱", FALSE },
#ifdef PAL_CLASSIC
   { kStatusParalyzed,  L"麻痹", FALSE },
#else
   { kStatusSlow,       L"迟缓", FALSE },
#endif
   { kStatusSleep,      L"昏睡", FALSE },
   { kStatusSilence,    L"封魔", FALSE },
   { kStatusBravery,    L"勇猛", TRUE  },
   { kStatusProtect,    L"保护", TRUE  },
   { kStatusHaste,      L"加速", TRUE  },
   { kStatusDualAttack, L"连击", TRUE  },
   { kStatusPuppet,     L"傀儡", FALSE },
};

//
// 状态标签：淡色底 + 细边 + 文字。返回标签宽度。
//
static int
MM_DrawTag(
   LPCWSTR        pszText,
   int            x,
   int            y,
   int            iScale,
   Uint32         rgbaFill,
   Uint32         rgbaEdge,
   Uint32         rgbaText
)
{
   int iPad = iScale * 3;
   int w = MM_TextWidthW(pszText, iScale) + iPad * 2;
   int h = 16 * iScale + iPad * 2;

   MM_FillRect(x, y, w, h, rgbaFill);
   MM_FrameRect(x, y, w, h, (iScale > 2) ? 2 : 1, rgbaEdge);
   MM_DrawTextW(pszText, x + iPad, y + iPad, iScale, rgbaText, 0);

   return w;
}

typedef struct tagMM_STATUS_TAG
{
   WCHAR   szText[48];
   Uint32  rgbaFill, rgbaEdge, rgbaText;
} MM_STATUS_TAG;

static BOOL
MM_FlowTagEx(
   LPCWSTR        pszText,
   int           *piX,
   int           *piY,
   int            iX0,
   int            iMaxX,
   int            iMaxY,
   int            iScale,
   Uint32         rgbaFill,
   Uint32         rgbaEdge,
   Uint32         rgbaText,
   BOOL           fDraw
)
{
   int iSc = iScale;
   int w;

   while (iSc > 1 && MM_TextWidthW(pszText, iSc) + iSc * 6 > iMaxX - iX0)
   {
      iSc--;
   }

   w = MM_TextWidthW(pszText, iSc) + iSc * 6;

   if (*piX + w > iMaxX && *piX > iX0)
   {
      *piX = iX0;
      *piY += 16 * iScale + iScale * 6 + iScale * 2;
   }

   if (*piY + 16 * iSc + iSc * 6 > iMaxY)
   {
      return FALSE;
   }

   if (fDraw)
   {
      MM_DrawTag(pszText, *piX, *piY, iSc, rgbaFill, rgbaEdge, rgbaText);
   }
   *piX += w + iScale * 2;

   return TRUE;
}

//
// 在指定区域内按行流式画一个状态标签：放不下就换行，整块区域都放不下返回 FALSE。
// 标签比区域还宽时自动缩小字号，避免压到旁边的法术按钮区域。
//
static BOOL
MM_FlowTag(
   LPCWSTR        pszText,
   int           *piX,
   int           *piY,
   int            iX0,
   int            iMaxX,
   int            iMaxY,
   int            iScale,
   Uint32         rgbaFill,
   Uint32         rgbaEdge,
   Uint32         rgbaText
)
{
   return MM_FlowTagEx(pszText, piX, piY, iX0, iMaxX, iMaxY, iScale,
      rgbaFill, rgbaEdge, rgbaText, TRUE);
}

//
// 只试排版不画：用来先挑一个能把当前所有状态标签都放下的最大字号。
//
static BOOL
MM_FlowTagFits(
   LPCWSTR        pszText,
   int           *piX,
   int           *piY,
   int            iX0,
   int            iMaxX,
   int            iMaxY,
   int            iScale
)
{
   return MM_FlowTagEx(pszText, piX, piY, iX0, iMaxX, iMaxY, iScale,
      0, 0, 0, FALSE);
}

//
// 行动顺序：谁先动。
//   · 执行阶段：直接读游戏排好的 g_Battle.ActionQueue——已经动过的灰掉，正在动的高亮；
//     阵亡的单位（敌人 wObjectID==0，或我方体力为 0 且无傀儡）不进队列，后面的人立刻补位，
//     不会留下空位把高亮挤歪；
//   · 选指令阶段：队列还没排，按身法估一个顺序（算法和 fight.c 里排队的一样：敌人
//     (等级 + 6) * 3 + 身法；我方 PAL_GetPlayerDexterity，加速时 ×3）。已阵亡的单位同样不显示。
// 修订版战斗（!PAL_CLASSIC）没有 ActionQueue，按蓄满时间 flTimeMeter 排。
//
#define MM_ORDER_MAX 16

typedef struct
{
   BOOL  fEnemy;
   WORD  wIndex;
   BOOL  fSecond;     // 第二次行动
   BOOL  fDone;       // 已经动过
   BOOL  fNow;        // 正在动
} MM_ORDER_ITEM;

static int
MM_BuildOrder(
   MM_ORDER_ITEM *rg,
   int            iMax
)
{
   int i, j, n = 0;

#ifdef PAL_CLASSIC
   if (g_Battle.Phase == kBattlePhasePerformAction)
   {
      for (i = 0; i < MAX_ACTIONQUEUE_ITEMS && n < iMax; i++)
      {
         WORD wIndex = g_Battle.ActionQueue[i].wIndex;

         if (g_Battle.ActionQueue[i].wDexterity == 0xFFFF ||
            wIndex == 0xFFFF)
         {
            continue;
         }

         //
         // 回合中途阵亡的单位：引擎执行到它时什么都不做直接跳过，
         // 行动条上也要立刻去掉，后面的单位向前补位，高亮跟着队列走。
         //
         if (g_Battle.ActionQueue[i].fIsEnemy)
         {
            if (wIndex > g_Battle.wMaxEnemyIndex ||
               g_Battle.rgEnemy[wIndex].wObjectID == 0)
            {
               continue;
            }
         }
         else
         {
            WORD wRole;

            if (wIndex > gpGlobals->wMaxPartyMemberIndex)
            {
               continue;
            }

            wRole = gpGlobals->rgParty[wIndex].wPlayerRole;

            if (gpGlobals->g.PlayerRoles.rgwHP[wRole] == 0 &&
               gpGlobals->rgPlayerStatus[wRole][kStatusPuppet] == 0)
            {
               continue;
            }
         }

         rg[n].fEnemy = g_Battle.ActionQueue[i].fIsEnemy;
         rg[n].wIndex = wIndex;
         rg[n].fSecond = g_Battle.ActionQueue[i].fIsSecond;
         rg[n].fDone = (i < g_Battle.iCurAction);
         rg[n].fNow = (i == g_Battle.iCurAction);
         n++;
      }

      return n;
   }
#endif

   //
   // 队列还没排：按身法估一个顺序
   //
   {
      SHORT rgDex[MM_ORDER_MAX];

      for (i = 0; i <= g_Battle.wMaxEnemyIndex && n < iMax; i++)
      {
         if (g_Battle.rgEnemy[i].wObjectID == 0)
         {
            continue;
         }

         rg[n].fEnemy = TRUE;
         rg[n].wIndex = (WORD)i;
         rg[n].fSecond = FALSE;
         rg[n].fDone = FALSE;
         rg[n].fNow = FALSE;
#ifdef PAL_CLASSIC
         rgDex[n] = (SHORT)((g_Battle.rgEnemy[i].e.wLevel + 6) * 3 +
            (SHORT)g_Battle.rgEnemy[i].e.wDexterity);
#else
         rgDex[n] = (SHORT)g_Battle.rgEnemy[i].flTimeMeter;
#endif
         n++;
      }

      for (i = 0; i <= gpGlobals->wMaxPartyMemberIndex && n < iMax; i++)
      {
         WORD wRole = gpGlobals->rgParty[i].wPlayerRole;

         if (gpGlobals->g.PlayerRoles.rgwHP[wRole] == 0 &&
            gpGlobals->rgPlayerStatus[wRole][kStatusPuppet] == 0)
         {
            continue;
         }

         rg[n].fEnemy = FALSE;
         rg[n].wIndex = (WORD)i;
         rg[n].fSecond = FALSE;
         rg[n].fDone = FALSE;
         rg[n].fNow = FALSE;
#ifdef PAL_CLASSIC
         {
            WORD wDex = PAL_GetPlayerDexterity(wRole);

            if (gpGlobals->rgPlayerStatus[wRole][kStatusHaste] != 0)
            {
               wDex *= 3;
            }
            if (wDex > 999) wDex = 999;

            rgDex[n] = (SHORT)wDex;
         }
#else
         rgDex[n] = (SHORT)g_Battle.rgPlayer[i].flTimeMeter;
#endif
         n++;
      }

      //
      // 身法大的先动
      //
      for (i = 0; i < n; i++)
      {
         for (j = i + 1; j < n; j++)
         {
            if (rgDex[j] > rgDex[i])
            {
               SHORT         tDex = rgDex[i];
               MM_ORDER_ITEM tItem = rg[i];

               rgDex[i] = rgDex[j];
               rgDex[j] = tDex;
               rg[i] = rg[j];
               rg[j] = tItem;
            }
         }
      }
   }

   return n;
}

//
// 行动顺序条：返回占用的高度
//
static int
MM_DrawOrderBar(
   int      x,
   int      y,
   int      w,
   int      iScale,
   Uint32   rgbaHead,
   Uint32   rgbaAllyFill,  Uint32 rgbaAllyEdge,  Uint32 rgbaAllyText,
   Uint32   rgbaEnemyFill, Uint32 rgbaEnemyEdge, Uint32 rgbaEnemyText,
   Uint32   rgbaDoneFill,  Uint32 rgbaDoneEdge,  Uint32 rgbaDoneText,
   Uint32   rgbaNowEdge
)
{
   MM_ORDER_ITEM rg[MM_ORDER_MAX];
   WCHAR         szName[64], szCut[64];
   int           n = MM_BuildOrder(rg, MM_ORDER_MAX);
   int           iPad = iScale * 3;
   int           iItemH = 16 * iScale + iPad * 2;
   int           iGap = iScale * 2;
   int           iMinW = 16 * iScale * 2 + iPad * 2;
   int           iItemW, iCurX = x, i, nFit;

   if (n <= 0)
   {
      return 0;
   }

   //
   // 条目等分整行；放不下就只画前几个
   //
   iItemW = (w - iGap * (n - 1)) / n;

   if (iItemW < iMinW)
   {
      iItemW = iMinW;
      nFit = (w + iGap) / (iItemW + iGap);
      if (nFit < 1) nFit = 1;
      if (nFit < n) n = nFit;
   }

   for (i = 0; i < n; i++)
   {
      LPCWSTR pszName;
      int     iTextW, iMaxTextW, k, wAcc, wEll;

      if (rg[i].fEnemy)
      {
         if (rg[i].wIndex > g_Battle.wMaxEnemyIndex)
         {
            continue;
         }
         pszName = PAL_GetWord(g_Battle.rgEnemy[rg[i].wIndex].wObjectID);
      }
      else
      {
         if (rg[i].wIndex > gpGlobals->wMaxPartyMemberIndex)
         {
            continue;
         }
         pszName = PAL_GetWord(gpGlobals->g.PlayerRoles.rgwName[gpGlobals->rgParty[rg[i].wIndex].wPlayerRole]);
      }

      if (rg[i].fSecond)
      {
         PAL_swprintf(szName, sizeof(szName) / sizeof(WCHAR), L"%ls·2", pszName);
         pszName = szName;
      }

      //
      // 名字放不下就截断加省略号
      //
      iMaxTextW = iItemW - iPad * 2;
      iTextW = MM_TextWidthW(pszName, iScale);

      if (iTextW > iMaxTextW)
      {
         wEll = MM_TextWidthW(L"..", iScale);
         wAcc = 0;
         k = 0;

         while (pszName[k] != L'\0' && k < (int)(sizeof(szCut) / sizeof(WCHAR)) - 3)
         {
            int a = MM_GlyphAdvance(pszName[k], iScale);

            if (wAcc + a + wEll > iMaxTextW)
            {
               break;
            }

            szCut[k] = pszName[k];
            wAcc += a;
            k++;
         }

         szCut[k] = L'.';
         szCut[k + 1] = L'.';
         szCut[k + 2] = L'\0';
         pszName = szCut;
         iTextW = MM_TextWidthW(pszName, iScale);
      }

      MM_FillRect(iCurX, y, iItemW, iItemH,
         rg[i].fDone ? rgbaDoneFill : (rg[i].fEnemy ? rgbaEnemyFill : rgbaAllyFill));
      MM_FrameRect(iCurX, y, iItemW, iItemH,
         rg[i].fNow ? ((iScale > 2) ? iScale : 2) : ((iScale > 2) ? 2 : 1),
         rg[i].fNow ? rgbaNowEdge : (rg[i].fDone ? rgbaDoneEdge : (rg[i].fEnemy ? rgbaEnemyEdge : rgbaAllyEdge)));
      MM_DrawTextW(pszName, iCurX + (iItemW - iTextW) / 2, y + iPad, iScale,
         rg[i].fDone ? rgbaDoneText : (rg[i].fEnemy ? rgbaEnemyText : rgbaAllyText), 0);

      iCurX += iItemW + iGap;
   }

   return iItemH;
}

//
// 副屏快捷法术条目：收集后按「当前用得上 / 常用」排序并分页；同功能的法术里
// 弱版本排到同组强版本后面（第一页放不下就翻页），不再直接隐藏。
// iCat：0 复活、1 治疗、2 解除异常、3 攻击、4 增益、5 特殊
//
typedef struct
{
   WORD wMagic;
   WORD wCost;
   BOOL fOn;
   int  iCat;
   int  iNeed;
   int  iPower;
} MM_BATTLE_SPELL;

static BOOL
MM_BattleSpellNeeded(
   const SUPPORT_MAGIC_INFO *pInfo
)
{
   int i, j;

   for (i = 0; i <= (int)gpGlobals->wMaxPartyMemberIndex; i++)
   {
      WORD wRole = gpGlobals->rgParty[i].wPlayerRole;
      WORD wHP = gpGlobals->g.PlayerRoles.rgwHP[wRole];
      WORD wMaxHP = gpGlobals->g.PlayerRoles.rgwMaxHP[wRole];

      if (pInfo->fRevive)
      {
         if (wHP == 0)
         {
            return TRUE;
         }
      }
      else if (pInfo->iHealAmount > 0)
      {
         if (wHP > 0 && wHP < wMaxHP)
         {
            return TRUE;
         }
      }
      else if (pInfo->fStatus)
      {
         if (wHP > 0 && pInfo->wStatusID < kStatusAll &&
            gpGlobals->rgPlayerStatus[wRole][pInfo->wStatusID] < pInfo->wStatusRound)
         {
            return TRUE;
         }
      }
      else if (pInfo->fRemoveStatus)
      {
         if (wHP > 0 && pInfo->wRemoveStatusID < kStatusAll &&
            gpGlobals->rgPlayerStatus[wRole][pInfo->wRemoveStatusID] > 0)
         {
            return TRUE;
         }
      }
      else if (pInfo->fCurePoison)
      {
         for (j = 0; j < MAX_POISONS; j++)
         {
            WORD wPoison = gpGlobals->rgPoisonStatus[j][i].wPoisonID;

            if (wPoison == 0 || wPoison >= MAX_OBJECTS)
            {
               continue;
            }
            if (pInfo->nCurePoisonKinds > 0)
            {
               int k;
               for (k = 0; k < pInfo->nCurePoisonKinds; k++)
               {
                  if (pInfo->rgwCurePoisonKinds[k] == wPoison)
                  {
                     return TRUE;
                  }
               }
            }
            else if (pInfo->wCurePoisonLevel > 0)
            {
               if (gpGlobals->g.rgObject[wPoison].poison.wPoisonLevel <= pInfo->wCurePoisonLevel)
               {
                  return TRUE;
               }
            }
            else
            {
               return TRUE;
            }
         }
      }
   }

   return FALSE;
}

static VOID
MM_BattleSpellInit(
   WORD             wMagic,
   WORD             wCost,
   BOOL             fOn,
   WORD             wRole,
   MM_BATTLE_SPELL *p
)
{
   SUPPORT_MAGIC_INFO Info;
   LPMAGIC            pMagic;
   WORD               wFlags;
   SHORT              sBase;

   memset(p, 0, sizeof(*p));
   p->wMagic = wMagic;
   p->wCost = wCost;
   p->fOn = fOn;

   pMagic = &gpGlobals->g.lprgMagic[gpGlobals->g.rgObject[wMagic].magic.wMagicNumber];
   wFlags = gpGlobals->g.rgObject[wMagic].magic.wFlags;
   sBase = (SHORT)pMagic->wBaseDamage;

   PAL_GetSupportMagicInfo(wMagic, &Info);

   if (Info.fRevive)
   {
      p->iCat = 0;
      p->iPower = (int)Info.wReviveStrength;
      p->iNeed = MM_BattleSpellNeeded(&Info);
   }
   else if (Info.iHealAmount > 0)
   {
      p->iCat = 1;
      p->iPower = Info.iHealAmount;
      p->iNeed = MM_BattleSpellNeeded(&Info);
   }
   else if (Info.fRemoveStatus || Info.fCurePoison)
   {
      p->iCat = 2;
      if (Info.fCurePoison)
      {
         p->iPower = (Info.nCurePoisonKinds > 0) ? Info.nCurePoisonKinds : (int)Info.wCurePoisonLevel;
      }
      else
      {
         p->iPower = 1;
      }
      p->iNeed = MM_BattleSpellNeeded(&Info);
   }
   else if (Info.fStatus)
   {
      p->iCat = 4;
      p->iPower = (int)Info.wStatusRound;
      p->iNeed = MM_BattleSpellNeeded(&Info);
   }
   else if (wFlags & kMagicFlagUsableToEnemy)
   {
      p->iCat = 3;
      p->iNeed = TRUE;
      if (sBase > 0)
      {
         p->iPower = PAL_BattleEstimateMagicDamage(wRole, wMagic, NULL);
         if (p->iPower <= 0)
         {
            p->iPower = (int)sBase;
         }
      }
      else
      {
         // 乾坤一掷 / 回梦 / 飞龙探云手等特殊攻击：保留，排在普通攻击之后
         p->iPower = 0;
      }
   }
   else
   {
      p->iCat = 5;
      p->iPower = 0;
      p->iNeed = FALSE;
   }
}

static BOOL
MM_BattleSpellBefore(
   const MM_BATTLE_SPELL *a,
   const MM_BATTLE_SPELL *b
)
{
   if (a->fOn != b->fOn)
   {
      return a->fOn;
   }
   if (a->iNeed != b->iNeed)
   {
      return a->iNeed != 0;
   }
   if (a->iCat != b->iCat)
   {
      return a->iCat < b->iCat;
   }
   if (a->iPower != b->iPower)
   {
      return a->iPower > b->iPower;
   }
   if (a->wCost != b->wCost)
   {
      return a->wCost < b->wCost;
   }
   return a->wMagic < b->wMagic;
}

static int
MM_BattleSpellsSort(
   MM_BATTLE_SPELL *rgSpell,
   int              nSpell
)
{
   int i, j;

   //
   // 插入排序：真气够用 > 当前需要 > 类别 > 威力 > 低耗
   // 同功能组内威力高的自然排在前面，威力弱的往后排，超出第一页就交给分页
   //
   for (i = 1; i < nSpell; i++)
   {
      MM_BATTLE_SPELL Tmp = rgSpell[i];

      for (j = i; j > 0 && MM_BattleSpellBefore(&Tmp, &rgSpell[j - 1]); j--)
      {
         rgSpell[j] = rgSpell[j - 1];
      }
      rgSpell[j] = Tmp;
   }

   return nSpell;
}

//
// 按当前按钮尺寸，从 iStart 开始往一行行流式排法术按钮，返回本页结束后
// 下一个法术的下标（排到 iBtnBottom 放不下就停）。
//
static int
MM_BattleSpellPageEnd(
   const MM_BATTLE_SPELL *rgSpell,
   int            nSpell,
   int            iStart,
   int            tx,
   int            iMaxX,
   int            iBtnY0,
   int            iBtnBottom,
   int            iScaleBtn,
   int            iBtnH,
   int            iBtnGapX,
   int            iBtnGapY
)
{
   int iBtnX = tx, iBtnY = iBtnY0, s;

   for (s = iStart; s < nSpell; s++)
   {
      int iBtnW = MM_TextWidthW(PAL_GetWord(rgSpell[s].wMagic), iScaleBtn) + iScaleBtn * 2;

      if (iBtnX + iBtnW > iMaxX && iBtnX > tx)
      {
         iBtnX = tx;
         iBtnY += iBtnH + iBtnGapY;
      }
      if (iBtnY + iBtnH > iBtnBottom)
      {
         break;
      }
      iBtnX += iBtnW + iBtnGapX;
   }

   return s;
}

static VOID
MM_RenderBattle(
   VOID
)
{
   const int W = g_mm.iOutW, H = g_mm.iOutH;
   int       iRef = (W < H) ? W : H;
   int       iMargin = iRef / 20, iBorder = 0, iMarginX;
   int       iScaleTag, iScaleOrder, iFace, iFaceX, iCardH, iParty, nPlayers, i;
   int       iOrderH, iTop;
   BOOL      fParchment = FALSE;
   Uint32    rgbaHead;
   Uint32    rgbaBuffFill, rgbaBuffEdge, rgbaBuffText;
   Uint32    rgbaDebuffFill, rgbaDebuffEdge, rgbaDebuffText;
   Uint32    rgbaGuardFill, rgbaGuardEdge, rgbaGuardText;
   Uint32    rgbaDeadFill, rgbaDeadEdge, rgbaDeadText;
   Uint32    rgbaBtnFillHot, rgbaBtnEdgeHot, rgbaBtnTextHot;
   Uint32    rgbaBtnFill, rgbaBtnEdge, rgbaBtnText;
   Uint32    rgbaBtnOffFill, rgbaBtnOffEdge, rgbaBtnOffText;
   Uint32    rgbaPaper;
   SDL_Color *pPal;

   s_nBattleBtn = 0;
   s_nBattlePageBtn = 0;

   if (iMargin < 4)
   {
      iMargin = 4;
   }

   for (i = 0; i < W * H; i++)
   {
      g_mm.pOut[i] = MM_COLOR(0x0D, 0x0B, 0x08);
   }

   s_clipX0 = 0;
   s_clipY0 = 0;
   s_clipX1 = W;
   s_clipY1 = H;

   if (gpGlobals == NULL || gpGlobals->g.rgObject == NULL)
   {
      return;
   }

   //
   // 底：跟商店页一样用主屏那张羊皮纸面板，纸纹疏密和色调都对齐主屏
   //
   if (VIDEO_HD_PanelSource() != NULL)
   {
      MM_DrawPanel9(iRef / 14, 1.6);
      MM_TintAll(MM_COLOR(0xFF, 0xEA, 0xD2), 8, 0, -7);
      fParchment = TRUE;
      iBorder = iRef / 14;
   }

   if (!fParchment)
   {
      int iScaleBox = iRef / 270;

      if (iScaleBox < 2) iScaleBox = 2;
      if (iScaleBox > 8) iScaleBox = 8;

      iBorder = MM_DrawBox(0, 0, W, H, 1, iScaleBox);
      if (iBorder > 0)
      {
         fParchment = TRUE;
      }
   }

   if (iBorder > 0)
   {
      iMargin = iBorder + iRef / 60;
   }

   //
   // 副屏面板左右边框很宽，这里只留很小的横向内边距，把空间尽量让给内容
   //
   iMarginX = iRef / 32;
   if (iMarginX < 4)
   {
      iMarginX = 4;
   }

   if (fParchment)
   {
      rgbaPaper = MM_COLOR(0xF6, 0xCE, 0x91);
      rgbaHead = MM_COLOR(0x78, 0x50, 0x28);
      rgbaBuffFill = MM_COLOR(0xD8, 0xE6, 0xBE);
      rgbaBuffEdge = MM_COLOR(0x4E, 0x8A, 0x3A);
      rgbaBuffText = MM_COLOR(0x1E, 0x5A, 0x1E);
      rgbaDebuffFill = MM_COLOR(0xF2, 0xD4, 0xC8);
      rgbaDebuffEdge = MM_COLOR(0xA8, 0x3A, 0x2A);
      rgbaDebuffText = MM_COLOR(0x8A, 0x20, 0x16);
      rgbaGuardFill = MM_COLOR(0xCC, 0xDC, 0xEE);
      rgbaGuardEdge = MM_COLOR(0x3A, 0x6A, 0xA8);
      rgbaGuardText = MM_COLOR(0x1E, 0x44, 0x7A);
      rgbaDeadFill = MM_COLOR(0xD8, 0xD0, 0xC4);
      rgbaDeadEdge = MM_COLOR(0x7A, 0x70, 0x64);
      rgbaDeadText = MM_COLOR(0x4A, 0x44, 0x3C);
      rgbaBtnFillHot = MM_COLOR(0xF0, 0xCC, 0x84);    // 当前行动角色可用的法术：亮琥珀
      rgbaBtnEdgeHot = MM_COLOR(0x9A, 0x3E, 0x0E);
      rgbaBtnTextHot = MM_COLOR(0x2A, 0x12, 0x04);
      rgbaBtnFill = MM_COLOR(0xE8, 0xDC, 0xC4);       // 别人回合可用的法术：淡底
      rgbaBtnEdge = MM_COLOR(0xAC, 0x92, 0x6A);
      rgbaBtnText = MM_COLOR(0x62, 0x4C, 0x34);
      rgbaBtnOffFill = MM_COLOR(0xDA, 0xD2, 0xC6);    // 真气不够 / 沉默 / 阵亡
      rgbaBtnOffEdge = MM_COLOR(0x9A, 0x90, 0x82);
      rgbaBtnOffText = MM_COLOR(0x8A, 0x80, 0x70);
   }
   else
   {
      rgbaPaper = MM_COLOR(0x18, 0x14, 0x10);
      rgbaHead = MM_COLOR(0xC8, 0xA8, 0x6A);
      rgbaBuffFill = MM_COLOR(0x18, 0x30, 0x18);
      rgbaBuffEdge = MM_COLOR(0x4E, 0x8A, 0x3A);
      rgbaBuffText = MM_COLOR(0x8F, 0xE0, 0x8F);
      rgbaDebuffFill = MM_COLOR(0x38, 0x18, 0x14);
      rgbaDebuffEdge = MM_COLOR(0xA8, 0x3A, 0x2A);
      rgbaDebuffText = MM_COLOR(0xF0, 0x8A, 0x7A);
      rgbaGuardFill = MM_COLOR(0x14, 0x22, 0x38);
      rgbaGuardEdge = MM_COLOR(0x3A, 0x6A, 0xA8);
      rgbaGuardText = MM_COLOR(0x8A, 0xC0, 0xF0);
      rgbaDeadFill = MM_COLOR(0x28, 0x26, 0x22);
      rgbaDeadEdge = MM_COLOR(0x6A, 0x64, 0x5A);
      rgbaDeadText = MM_COLOR(0xB0, 0xA8, 0x98);
      rgbaBtnFillHot = MM_COLOR(0x5A, 0x3E, 0x1A);
      rgbaBtnEdgeHot = MM_COLOR(0xF0, 0xC0, 0x40);
      rgbaBtnTextHot = MM_COLOR(0xFF, 0xF0, 0xC8);
      rgbaBtnFill = MM_COLOR(0x2C, 0x24, 0x18);
      rgbaBtnEdge = MM_COLOR(0x7A, 0x62, 0x3C);
      rgbaBtnText = MM_COLOR(0xC8, 0xB0, 0x88);
      rgbaBtnOffFill = MM_COLOR(0x26, 0x24, 0x20);
      rgbaBtnOffEdge = MM_COLOR(0x5A, 0x54, 0x4A);
      rgbaBtnOffText = MM_COLOR(0x8A, 0x80, 0x6C);
   }

   iScaleTag = iRef / 300;
   if (iScaleTag < 1) iScaleTag = 1;
   if (iScaleTag > 5) iScaleTag = 5;

   iScaleOrder = iRef / 340;
   if (iScaleOrder < 1) iScaleOrder = 1;
   if (iScaleOrder > 5) iScaleOrder = 5;

   nPlayers = gpGlobals->wMaxPartyMemberIndex + 1;
   if (nPlayers < 1) nPlayers = 1;
   if (nPlayers > MAX_PLAYERS_IN_PARTY) nPlayers = MAX_PLAYERS_IN_PARTY;

   //
   // 顶部：行动顺序条（我方绿、敌方红、已经动过的灰、正在动的高亮）
   //
   iOrderH = MM_DrawOrderBar(iMarginX, iMargin, W - iMarginX * 2, iScaleOrder, rgbaHead,
      rgbaBuffFill, rgbaBuffEdge, rgbaBuffText,
      rgbaDebuffFill, rgbaDebuffEdge, rgbaDebuffText,
      rgbaDeadFill, rgbaDeadEdge, rgbaDeadText,
      fParchment ? MM_COLOR(0xE8, 0xA0, 0x20) : MM_COLOR(0xF0, 0xC0, 0x40));

   iTop = iMargin + iOrderH + iScaleTag * 8;

   iCardH = (H - iMargin - iTop) / nPlayers;
   iFace = iCardH * 3 / 5;
   if (iFace > W / 5) iFace = W / 5;
   if (iFace < 16) iFace = 16;

   //
   // 头像列靠左放到横向边界上，右侧尽量多留给法术列表
   //
   iFaceX = iMarginX;

   pPal = VIDEO_GetPalette();

   for (iParty = 0; iParty < nPlayers; iParty++)
   {
      WORD wRole = gpGlobals->rgParty[iParty].wPlayerRole;
      BOOL fDead = (gpGlobals->g.PlayerRoles.rgwHP[wRole] == 0);
      int  y = iTop + iParty * iCardH;
      int  tx = iFaceX + iFace + iRef / 80;
      int  iMaxX = W - iMarginX;
      int  iBtnBottom;
      int  iScaleBtn, iPad, iBtnH, iBtnGapX, iBtnGapY, iBtnX, iBtnY;
      int  iSpellMaxX, iArrowW, iArrowH, iArrowX, iArrowY0, iArrowGap, iScaleArrow;
      int  nPages, iPage, iPageStart, iPageEnd;
      int  rgPageStart[MAX_PLAYER_MAGICS + 1];
      int  iScaleSt, iStX0, iStMaxX, iStXCur, iStYCur, iStBottom;
      BOOL fPager;
      BOOL fSilence = (gpGlobals->rgPlayerStatus[wRole][kStatusSilence] != 0);
      BOOL fMyTurn = (g_Battle.UI.state == kBattleUISelectMove &&
         g_Battle.UI.MenuState == kBattleMenuMain &&
         !gpGlobals->fAutoBattle &&
         (int)g_Battle.UI.wCurPlayerIndex == iParty);
      MM_BATTLE_SPELL rgSpell[MAX_PLAYER_MAGICS];
      int  nSpell = 0, s, j;

      //
      // 头像：跟主屏状态卡同一张（界面精灵里的头像帧），美术包里有高清图就用高清图
      // 不铺黑底：透明像素直接露出羊皮纸底，按 alpha 与底图混合
      //

      {
         LPCBITMAPRLE pFace = PAL_SpriteGetFrame(gpSpriteUI, SPRITENUM_PLAYERFACE_FIRST + wRole);

         if (pFace != NULL)
         {
            SDL_Surface *pHD = VIDEO_HD_PictureForRLE(pFace);
            const BYTE  *p = (const BYTE *)pFace;
            int          iW, iH;

            if (p[0] == 0x02 && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x00)
            {
               p += 4;
            }
            iW = p[0] | (p[1] << 8);
            iH = p[2] | (p[3] << 8);

            if (pHD != NULL)
            {
               MM_DrawSurface(pHD, iFaceX, y, iFace, iFace);
            }
            else if (iW > 0 && iH > 0 && iW <= 512 && iH <= 512)
            {
               int iScale = iFace / ((iW > iH) ? iW : iH);

               if (iScale < 1) iScale = 1;
               MM_DrawRLE((const BYTE *)pFace, iFaceX + (iFace - iW * iScale) / 2,
                  y + (iFace - iH * iScale) / 2, iScale);
            }
         }
      }

      //
      // 法术快捷按钮：每个角色会用的战斗中仙术各一个按钮（按法术对象 ID 排，跟主屏仙术列表一致）。
      // 不显示角色名字，整块右侧都给按钮；字比原来放大两倍。
      // 当前行动角色的可用按钮亮琥珀色、可点；别人回合的淡底不可点；真气不够 / 沉默 / 阵亡的灰掉。
      //
      for (s = 0; s < MAX_PLAYER_MAGICS; s++)
      {
         WORD wMagic = gpGlobals->g.PlayerRoles.rgwMagic[s][wRole];
         WORD wCost;
         BOOL fOn;

         if (wMagic == 0 || wMagic >= MAX_OBJECTS)
         {
            continue;
         }
         if (!(gpGlobals->g.rgObject[wMagic].magic.wFlags & kMagicFlagUsableInBattle))
         {
            continue;
         }

         for (j = 0; j < nSpell; j++)
         {
            if (rgSpell[j].wMagic == wMagic)
            {
               break;
            }
         }
         if (j < nSpell)
         {
            continue;      // 重复的只画一次
         }

         wCost = gpGlobals->g.lprgMagic[gpGlobals->g.rgObject[wMagic].magic.wMagicNumber].wCostMP;
         fOn = !fDead && !fSilence && wCost <= gpGlobals->g.PlayerRoles.rgwMP[wRole];

         MM_BattleSpellInit(wMagic, wCost, fOn, wRole, &rgSpell[nSpell++]);
      }

      nSpell = MM_BattleSpellsSort(rgSpell, nSpell);

      iScaleBtn = iScaleTag;
      if (iScaleBtn >= 3)
      {
         iScaleBtn--;
      }
      iScaleBtn *= 2;         // 原来的基础上放大两倍（1080 宽副屏：2 → 4）
      if (iScaleBtn > 6)
      {
         iScaleBtn = 6;
      }
      iPad = iScaleBtn;
      iBtnH = 16 * iScaleBtn + iPad * 2;
      iBtnGapX = iScaleBtn * 2;
      iBtnGapY = iScaleBtn;
      iBtnX = tx;
      iBtnY = y;
      iBtnBottom = y + iCardH - iScaleTag * 2;

      //
      // 法术多到一张卡放不下时分页，保持按钮大小不变；
      // 翻页按钮做成两个垂直排列的上下箭头，紧贴最右边界，按钮做得比法术按钮窄，
      // 只有需要翻页的卡片才在右侧留出箭头条宽度，其余卡片法术列表用满整个宽度。
      //
      fPager = (nSpell > 0 &&
         MM_BattleSpellPageEnd(rgSpell, nSpell, 0, tx, iMaxX, iBtnY, iBtnBottom,
            iScaleBtn, iBtnH, iBtnGapX, iBtnGapY) < nSpell);

      iSpellMaxX = iMaxX;
      iArrowW = 0;
      iArrowH = 0;
      iArrowX = iMaxX;
      iArrowY0 = iBtnY;
      iArrowGap = iBtnGapY;
      iScaleArrow = 1;
      if (fPager)
      {
         int iAvailH = iBtnBottom - iBtnY;

         iArrowW = iRef / 26;
         if (iArrowW < 18)
         {
            iArrowW = 18;
         }
         iArrowH = iBtnH;
         if (iArrowH * 2 + iArrowGap > iAvailH)
         {
            iArrowH = (iAvailH - iArrowGap) / 2;
         }
         if (iArrowH < 18)
         {
            iArrowH = 18;
         }
         iArrowX = iMaxX - iArrowW;               // 右边缘贴住内容最右边界
         iSpellMaxX = iArrowX - iBtnGapY;
         if (iSpellMaxX < tx + iBtnH)
         {
            iSpellMaxX = tx + iBtnH;              // 至少能放下一个法术按钮
         }
         iArrowY0 = iBtnY + (iAvailH - (iArrowH * 2 + iArrowGap)) / 2;
         iScaleArrow = iArrowW / 18;
         if (iScaleArrow < 1)
         {
            iScaleArrow = 1;
         }
         if (iScaleArrow > 2)
         {
            iScaleArrow = 2;
         }
      }

      nPages = 0;
      for (s = 0; s < nSpell && nPages < MAX_PLAYER_MAGICS; )
      {
         int sNext;

         rgPageStart[nPages++] = s;
         sNext = MM_BattleSpellPageEnd(rgSpell, nSpell, s, tx, iSpellMaxX, iBtnY, iBtnBottom,
            iScaleBtn, iBtnH, iBtnGapX, iBtnGapY);
         if (sNext <= s)
         {
            sNext = s + 1;
         }
         s = sNext;
      }
      if (nPages == 0)
      {
         rgPageStart[0] = 0;
         nPages = 1;
      }

      iPage = s_rgiBattleSpellPage[iParty];
      if (iPage >= nPages)
      {
         iPage = nPages - 1;
      }
      if (iPage < 0)
      {
         iPage = 0;
      }
      s_rgiBattleSpellPage[iParty] = iPage;
      iPageStart = rgPageStart[iPage];
      iPageEnd = (iPage + 1 < nPages) ? rgPageStart[iPage + 1] : nSpell;

      for (s = iPageStart; s < iPageEnd; s++)
      {
         LPCWSTR pszSpell = PAL_GetWord(rgSpell[s].wMagic);
         int     iBtnW = MM_TextWidthW(pszSpell, iScaleBtn) + iPad * 2;
         BOOL    fOn = rgSpell[s].fOn;
         Uint32  rgbaFill, rgbaEdge, rgbaTxt;

         if (iBtnX + iBtnW > iSpellMaxX && iBtnX > tx)
         {
            iBtnX = tx;
            iBtnY += iBtnH + iBtnGapY;
         }
         if (iBtnY + iBtnH > iBtnBottom)
         {
            break;
         }

         if (!fOn)
         {
            rgbaFill = rgbaBtnOffFill;
            rgbaEdge = rgbaBtnOffEdge;
            rgbaTxt = rgbaBtnOffText;
         }
         else if (fMyTurn)
         {
            rgbaFill = rgbaBtnFillHot;
            rgbaEdge = rgbaBtnEdgeHot;
            rgbaTxt = rgbaBtnTextHot;
         }
         else
         {
            rgbaFill = rgbaBtnFill;
            rgbaEdge = rgbaBtnEdge;
            rgbaTxt = rgbaBtnText;
         }

         MM_FillRect(iBtnX, iBtnY, iBtnW, iBtnH, rgbaFill);
         MM_FrameRect(iBtnX, iBtnY, iBtnW, iBtnH, (iScaleBtn > 2) ? 2 : 1, rgbaEdge);
         MM_DrawTextW(pszSpell, iBtnX + iPad, iBtnY + iPad, iScaleBtn, rgbaTxt, 0);

         if (fOn && fMyTurn && s_nBattleBtn < MM_BATTLE_MAX_BTN)
         {
            MM_BATTLE_BTN *pBtn = &s_rgBattleBtn[s_nBattleBtn++];

            pBtn->x = iBtnX;
            pBtn->y = iBtnY;
            pBtn->w = iBtnW;
            pBtn->h = iBtnH;
            pBtn->iParty = iParty;
            pBtn->wMagic = rgSpell[s].wMagic;
         }

         iBtnX += iBtnW + iBtnGapX;
      }

      if (fPager && iArrowW > 0 && iArrowH > 0)
      {
         LPCWSTR pszArrow[2];
         int     k, iGlyphH = 16 * iScaleArrow;
         BOOL    fPrevOn = (iPage > 0);
         BOOL    fNextOn = (iPage + 1 < nPages);
         Uint32  rgbaFill, rgbaEdge, rgbaTxt;

         pszArrow[0] = L"↑";      // 上一页
         pszArrow[1] = L"↓";      // 下一页

         for (k = 0; k < 2; k++)
         {
            BOOL fOn2 = (k == 0) ? fPrevOn : fNextOn;
            int  iArrowY = iArrowY0 + k * (iArrowH + iArrowGap);
            int  iGlyphW = MM_TextWidthW(pszArrow[k], iScaleArrow);

            if (fOn2)
            {
               rgbaFill = rgbaBtnFill;
               rgbaEdge = rgbaBtnEdge;
               rgbaTxt = rgbaBtnText;
            }
            else
            {
               rgbaFill = rgbaBtnOffFill;
               rgbaEdge = rgbaBtnOffEdge;
               rgbaTxt = rgbaBtnOffText;
            }

            MM_FillRect(iArrowX, iArrowY, iArrowW, iArrowH, rgbaFill);
            MM_FrameRect(iArrowX, iArrowY, iArrowW, iArrowH, (iScaleBtn > 2) ? 2 : 1, rgbaEdge);
            MM_DrawTextW(pszArrow[k], iArrowX + (iArrowW - iGlyphW) / 2,
               iArrowY + (iArrowH - iGlyphH) / 2, iScaleArrow, rgbaTxt, 0);

            if (fOn2 && s_nBattlePageBtn < MM_BATTLE_MAX_PAGE_BTN)
            {
               MM_BATTLE_PAGE_BTN *pBtn = &s_rgBattlePageBtn[s_nBattlePageBtn++];

               pBtn->x = iArrowX;
               pBtn->y = iArrowY;
               pBtn->w = iArrowW;
               pBtn->h = iArrowH;
               pBtn->iParty = iParty;
               pBtn->iDelta = (k == 0) ? -1 : 1;
            }
         }
      }

      //
      // 角色状态（阵亡 / 增益减益 / 毒 / 防御）：画在头像下方的左栏里，
      // 不占用右侧的法术快捷键区域
      //
      iStX0 = iFaceX;
      iStMaxX = tx - iScaleTag;
      iStBottom = y + iCardH - iScaleTag * 2;
      iStYCur = y + iFace + iScaleTag * 2;

      {
         MM_STATUS_TAG rgTag[32];
         int           nTag = 0, k;

         //
         // 阵亡
         //
         if (fDead && nTag < (int)(sizeof(rgTag) / sizeof(rgTag[0])))
         {
            PAL_swprintf(rgTag[nTag].szText, sizeof(rgTag[nTag].szText) / sizeof(WCHAR), L"阵亡");
            rgTag[nTag].rgbaFill = rgbaDeadFill;
            rgTag[nTag].rgbaEdge = rgbaDeadEdge;
            rgTag[nTag].rgbaText = rgbaDeadText;
            nTag++;
         }

         //
         // 状态（增益 / 减益）：带上剩余回合数；超过 999 的是永久状态，不带数字
         //
         for (i = 0; i < (int)(sizeof(s_rgStatusName) / sizeof(s_rgStatusName[0])) &&
            nTag < (int)(sizeof(rgTag) / sizeof(rgTag[0])); i++)
         {
            WORD  wLeft = gpGlobals->rgPlayerStatus[wRole][s_rgStatusName[i].iStatus];
            WCHAR *pszText = rgTag[nTag].szText;

            if (wLeft == 0)
            {
               continue;
            }

            if (wLeft > 999)
            {
               PAL_swprintf(pszText, sizeof(rgTag[nTag].szText) / sizeof(WCHAR),
                  L"%ls", s_rgStatusName[i].pszName);
            }
            else
            {
               PAL_swprintf(pszText, sizeof(rgTag[nTag].szText) / sizeof(WCHAR),
                  L"%ls%d回合", s_rgStatusName[i].pszName, wLeft);
            }

            if (s_rgStatusName[i].fBuff)
            {
               rgTag[nTag].rgbaFill = rgbaBuffFill;
               rgTag[nTag].rgbaEdge = rgbaBuffEdge;
               rgTag[nTag].rgbaText = rgbaBuffText;
            }
            else
            {
               rgTag[nTag].rgbaFill = rgbaDebuffFill;
               rgTag[nTag].rgbaEdge = rgbaDebuffEdge;
               rgTag[nTag].rgbaText = rgbaDebuffText;
            }
            nTag++;
         }

         //
         // 毒：用原版的词条和它的颜色（调色板 wColor + 10 号色）
         //
         for (i = 0; i < MAX_POISONS && nTag < (int)(sizeof(rgTag) / sizeof(rgTag[0])); i++)
         {
            WORD    wPoison = gpGlobals->rgPoisonStatus[i][iParty].wPoisonID;
            LPCWSTR pszName;
            Uint32  rgbaPoison, rgbaPoisonFill;
            int     idx;

            if (wPoison == 0 || wPoison >= MAX_OBJECTS ||
               gpGlobals->g.rgObject[wPoison].poison.wPoisonLevel > 3)
            {
               continue;
            }

            pszName = PAL_GetWord(wPoison);
            idx = gpGlobals->g.rgObject[wPoison].poison.wColor + 10;

            if (pPal != NULL && idx >= 0 && idx < 256)
            {
               int r = pPal[idx].r, g = pPal[idx].g, b = pPal[idx].b;
               int pr = (rgbaPaper >> 16) & 0xFF, pg = (rgbaPaper >> 8) & 0xFF, pb = rgbaPaper & 0xFF;
               int mx = r;

               if (g > mx) mx = g;
               if (b > mx) mx = b;

               if (fParchment)
               {
                  //
                  // 浅色羊皮纸底：文字和边框用压暗后的原色，底色用较高比例的原色和纸底相混，
                  // 让瘴毒这类偏亮的毒名颜色也能跟纸底明显区分开
                  //
                  int fr = r, fg = g, fb = b;

                  if (mx > 96)
                  {
                     fr = r * 96 / mx;
                     fg = g * 96 / mx;
                     fb = b * 96 / mx;
                  }
                  else if (mx <= 0)
                  {
                     fr = 0x4A;
                     fg = 0x44;
                     fb = 0x3C;
                  }
                  rgbaPoison = MM_COLOR(fr, fg, fb);
                  rgbaPoisonFill = MM_COLOR((pr * 45 + r * 55) / 100,
                     (pg * 45 + g * 55) / 100,
                     (pb * 45 + b * 55) / 100);
               }
               else
               {
                  rgbaPoison = MM_COLOR(r, g, b);
                  rgbaPoisonFill = MM_COLOR((pr * 65 + r * 35) / 100,
                     (pg * 65 + g * 35) / 100,
                     (pb * 65 + b * 35) / 100);
               }
            }
            else
            {
               rgbaPoison = rgbaDebuffText;
               rgbaPoisonFill = rgbaDebuffFill;
            }

            PAL_swprintf(rgTag[nTag].szText, sizeof(rgTag[nTag].szText) / sizeof(WCHAR),
               L"%ls", pszName);
            rgTag[nTag].rgbaFill = rgbaPoisonFill;
            rgTag[nTag].rgbaEdge = rgbaPoison;
            rgTag[nTag].rgbaText = rgbaPoison;
            nTag++;
         }

         //
         // 防御中（本回合选了防御）
         //
         if (iParty < MAX_PLAYERS_IN_PARTY && g_Battle.rgPlayer[iParty].fDefending &&
            nTag < (int)(sizeof(rgTag) / sizeof(rgTag[0])))
         {
            PAL_swprintf(rgTag[nTag].szText, sizeof(rgTag[nTag].szText) / sizeof(WCHAR), L"防御");
            rgTag[nTag].rgbaFill = rgbaGuardFill;
            rgTag[nTag].rgbaEdge = rgbaGuardEdge;
            rgTag[nTag].rgbaText = rgbaGuardText;
            nTag++;
         }

         //
         // 按当前实际有的标签挑最大的能全部放下的字号（不再用最长模板一刀切压小）
         //
         iScaleSt = iScaleTag;
         while (iScaleSt > 1)
         {
            int  iXTry = iStX0, iYTry = iStYCur;
            BOOL fAllFit = TRUE;

            for (k = 0; k < nTag; k++)
            {
               if (!MM_FlowTagFits(rgTag[k].szText, &iXTry, &iYTry, iStX0, iStMaxX, iStBottom, iScaleSt))
               {
                  fAllFit = FALSE;
                  break;
               }
            }
            if (fAllFit)
            {
               break;
            }
            iScaleSt--;
         }

         iStXCur = iStX0;
         iStYCur = y + iFace + iScaleTag * 2;
         for (k = 0; k < nTag; k++)
         {
            if (!MM_FlowTag(rgTag[k].szText, &iStXCur, &iStYCur, iStX0, iStMaxX, iStBottom, iScaleSt,
               rgTag[k].rgbaFill, rgTag[k].rgbaEdge, rgTag[k].rgbaText))
            {
               break;
            }
         }
      }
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

   //
   // 左下角：主角世界坐标（整张地图 2080x2080 像素坐标）
   //
   {
      char szCoord[32];
      int  iGlyphH = 0, iScale;

      if (PAL_GetGlyphMask((uint16_t)'0', NULL, NULL, &iGlyphH, NULL, NULL) && iGlyphH > 0 &&
         iPlayerX >= 0 && iPlayerY >= 0)
      {
         snprintf(szCoord, sizeof(szCoord), "(%d,%d)", iPlayerX, iPlayerY);

         iScale = (iRef / 24 + iGlyphH / 2) / iGlyphH;
         if (iScale < 1) iScale = 1;
         if (iScale > 6) iScale = 6;

         MM_DrawText(ox + iBtnGap, oy + iOutH - iBtnGap - iGlyphH * iScale, iScale, szCoord,
            MM_COLOR(0xE8, 0xE0, 0xD0), MM_COLOR(0x10, 0x0C, 0x08));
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

      MM_SaveSettings();
      g_mm.qwNextRender = 0;
      return;
   }
}

static VOID
MM_Update(
   VOID
)
/*++
  Purpose:

    按当前地图 / 视口 / 调色板把一帧小地图送到副屏（有节流）。不管「角色能不能走」的状态。

--*/
{
   LPCPALMAP      lpMap;
   Uint64         qwNow;
   int            i, n;
   int            rgXY[16];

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

   qwNow = SDL_GetTicks();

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
MINIMAP_Frame(
   VOID
)
{
   MM_EnsureInit();

   if (gpGlobals == NULL)
   {
      return;
   }

   s_qwLastWalk = SDL_GetTicks();      // 能走到这一帧：角色可以走
   s_qwHoldUntil = 0;         // 回到走路了，「得到东西」的保留期结束
   s_fShop = FALSE;           // 商店也结束了
   s_fShopDrawn = FALSE;

   MM_Update();
}

VOID
MINIMAP_ScriptMove(
   VOID
)
{
   MM_EnsureInit();

   if (gpGlobals == NULL)
   {
      return;
   }

   //
   // 角色被脚本带着走（浮萍漂动、骑乘、自动行走、上下楼梯）：和玩家自己走一样，
   // 这一帧小地图要跟着更新。不碰「得到东西」的保留期（切场景的保留期由 0x59 另设）。
   //
   s_qwLastWalk = SDL_GetTicks();

   MM_Update();
}

//
// 战斗副屏：点法术快捷按钮 → 记下请求，等下一帧由 uibattle.c 的选指令阶段执行
//
static VOID
MM_BattleTap(
   int            x,
   int            y
)
{
   int i;

   if (!s_fBattleDrawn || s_fMagicReq)
   {
      return;
   }

   if (gpGlobals == NULL || !gpGlobals->fInBattle)
   {
      return;
   }

   if (g_Battle.UI.state != kBattleUISelectMove ||
      g_Battle.UI.MenuState != kBattleMenuMain ||
      gpGlobals->fAutoBattle)
   {
      return;
   }

   for (i = 0; i < s_nBattlePageBtn; i++)
   {
      const MM_BATTLE_PAGE_BTN *pBtn = &s_rgBattlePageBtn[i];

      if (x >= pBtn->x && x < pBtn->x + pBtn->w &&
         y >= pBtn->y && y < pBtn->y + pBtn->h)
      {
         s_rgiBattleSpellPage[pBtn->iParty] += pBtn->iDelta;
         s_qwBattleNext = 0;
         return;
      }
   }

   for (i = 0; i < s_nBattleBtn; i++)
   {
      const MM_BATTLE_BTN *pBtn = &s_rgBattleBtn[i];
      WORD wRole;
      WORD wCost;

      if (x < pBtn->x || x >= pBtn->x + pBtn->w ||
         y < pBtn->y || y >= pBtn->y + pBtn->h)
      {
         continue;
      }

      if ((int)g_Battle.UI.wCurPlayerIndex != pBtn->iParty)
      {
         return;
      }

      wRole = gpGlobals->rgParty[pBtn->iParty].wPlayerRole;
      wCost = gpGlobals->g.lprgMagic[gpGlobals->g.rgObject[pBtn->wMagic].magic.wMagicNumber].wCostMP;

      if (gpGlobals->g.PlayerRoles.rgwHP[wRole] == 0 ||
         gpGlobals->rgPlayerStatus[wRole][kStatusSilence] != 0 ||
         wCost > gpGlobals->g.PlayerRoles.rgwMP[wRole])
      {
         return;
      }

      s_fMagicReq = TRUE;
      s_iMagicReqParty = pBtn->iParty;
      s_wMagicReq = pBtn->wMagic;
      return;
   }
}

BOOL
MINIMAP_BattleTakeMagic(
   int           *piParty,
   WORD          *pwMagic
)
{
   if (!s_fMagicReq)
   {
      return FALSE;
   }

   s_fMagicReq = FALSE;

   if (piParty != NULL)
   {
      *piParty = s_iMagicReqParty;
   }
   if (pwMagic != NULL)
   {
      *pwMagic = s_wMagicReq;
   }

   return TRUE;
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

   //
   // 商店：副屏显示当前选中的道具（图标、名称、说明、价格、拥有数、金钱）
   //
   if (s_fShop)
   {
      Uint64 qwNow = SDL_GetTicks();
      int    rgXY[16];

      while (MM_PlatPollTaps(rgXY, 8) > 0)
      {
         // 商店里副屏不响应点按，攒着的丢掉
      }

      if (!s_fShopDrawn || qwNow >= s_qwShopNext)
      {
         MM_RenderShop();
         MM_PlatPresent();
         s_fShopDrawn = TRUE;
         s_qwShopNext = qwNow + 500;      // 买了东西之后金钱、拥有数会变，隔一阵重画
      }

      s_fShown = FALSE;
      s_fBlank = FALSE;
      return;
   }

   //
   // 战斗：副屏显示全队的状态（状态、毒、防御、阵亡）和每个人的法术快捷按钮
   //
   if (gpGlobals != NULL && gpGlobals->fInBattle)
   {
      Uint64 qwNow = SDL_GetTicks();
      int    rgXY[16];
      int    nTap, t;

      nTap = MM_PlatPollTaps(rgXY, 8);
      for (t = 0; t < nTap; t++)
      {
         MM_BattleTap(rgXY[t * 2], rgXY[t * 2 + 1]);
      }

      if (!s_fBattleDrawn || qwNow >= s_qwBattleNext)
      {
         MM_RenderBattle();
         MM_PlatPresent();
         s_fBattleDrawn = TRUE;
         s_qwBattleNext = qwNow + 200;      // 状态、毒每回合都在变，隔一阵重画
      }

      s_fShown = FALSE;
      s_fBlank = FALSE;
      return;
   }

   s_fBattleDrawn = FALSE;
   s_fMagicReq = FALSE;
   s_nBattleBtn = 0;
   s_nBattlePageBtn = 0;
   memset(s_rgiBattleSpellPage, 0, sizeof(s_rgiBattleSpellPage));

   if (s_fShown && SDL_GetTicks() - s_qwLastWalk <= MM_WALK_TIMEOUT_MS)
   {
      return;
   }

   //
   // 得到物品 / 金钱 / 法术后弹出的提示、切场景（楼梯 / 传送门 / 剧情切图）：脚本停在这儿等按键
   // 或者正在换图、淡入淡出，没有行走帧。小地图先留着；换了场景就把底图换成新地图的。
   // 之前已经黑掉了的（比如开箱子的动画超过 400 毫秒）重新画一帧推上去。
   //
   if (SDL_GetTicks() < s_qwHoldUntil && gpGlobals != NULL &&
      gpGlobals->fInMainGame && !gpGlobals->fInBattle)
   {
      LPCPALMAP lpMap = PAL_GetCurrentMap();

      if (lpMap != NULL)
      {
         BOOL fRedraw = !s_fShown;

         if (lpMap->iMapNum != g_mm.iIdxMap)
         {
            MM_BuildIndex(lpMap);
            fRedraw = TRUE;
         }
         if (!g_mm.fBaseValid)
         {
            MM_BuildBase();
         }

         if (g_mm.fBaseValid)
         {
            if (fRedraw)
            {
               MM_Render();
               MM_PlatPresent();
               s_fShown = TRUE;
               s_fBlank = FALSE;
            }
            return;
         }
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

VOID
MINIMAP_ShopItem(
   WORD           wObjectID,
   BOOL           fSelling
)
{
   MM_EnsureInit();

   if (wObjectID == 0 || wObjectID >= MAX_OBJECTS)
   {
      return;
   }

   s_fShop = TRUE;
   s_fShopSell = fSelling;

   if (s_wShopItem != wObjectID || !s_fShopDrawn)
   {
      s_wShopItem = wObjectID;
      s_fShopDrawn = FALSE;      // 换了道具：下一帧重画
   }
}

VOID
MINIMAP_ShopLeave(
   VOID
)
{
   MM_EnsureInit();

   s_fShop = FALSE;
   s_fShopDrawn = FALSE;
   s_wShopItem = 0;
   s_wCmpItem = 0;      // 下次进商店重新算一遍（队伍装备可能变了）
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

   MM_SaveSettings();
   g_mm.qwNextRender = 0;
   return TRUE;
}

BOOL
MINIMAP_Zoom(
   int            iDelta
)
{
   int iOld;

   MM_EnsureInit();

   if (!g_mm.fOpen || !s_fShown || iDelta == 0)
   {
      return FALSE;
   }

   iOld = g_mm.iZoom;
   g_mm.iZoom = SDL_clamp(g_mm.iZoom + iDelta, 0, MM_ZOOM_COUNT - 1);

   if (g_mm.iZoom == iOld)
   {
      return FALSE;
   }

   MM_SaveSettings();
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
