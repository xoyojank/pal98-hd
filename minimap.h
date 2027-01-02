/* -*- mode: c; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// 小地图（副屏）：整张地图的缩略底图 + 主角 / NPC / 宝物定位点 + 可视范围白框。
// 规则参考 IllegalCreed/type-pal 的 packages/game/src/tools/minimap-*.ts：
//   · 底图是整张地图（64x128 块，世界 2080x2080 像素）的缩略图，换图时重建；
//   · 事件对象按触发脚本分类：给东西的算宝物点（道具 / 金钱 / 法术），切场景的算传送门（不标），
//     其余有精灵的算 NPC 点；NPC 点和宝物点各自可以开关；
//   · 白框是当前可视范围（320x200），主角点恒画；
//   · 缩放档位是「视野的世界像素宽度」：2080 全图、1280、960、640（默认，放到最大）。
// 画面只往副屏送（Android 上是 Presentation），主屏不画。
//

#ifndef PAL_MINIMAP_H
#define PAL_MINIMAP_H

#include "common.h"

PAL_C_LINKAGE_BEGIN

//
// 每个逻辑帧调用一次（PAL_StartFrame）。没有副屏时什么都不做。
//
VOID
MINIMAP_Frame(
   VOID
);

//
// 角色被脚本带着走（浮萍漂动、骑乘、自动行走、上下楼梯）：和玩家自己走一样，
// 这一帧小地图要跟着更新（不结束「得到东西」的保留期）。
//
VOID
MINIMAP_ScriptMove(
   VOID
);

//
// 事件泵里顺手调一次：角色不能走的时候（对话、菜单、战斗、切场景）把副屏上的小地图清掉。
//
VOID
MINIMAP_Tick(
   VOID
);

//
// 不走路、但地图还有意义的画面（得到物品 / 金钱 / 法术后弹出的提示）：让副屏上的小地图先留着，
// 到下一次行走帧或者超时为止。进了战斗、离开游戏、换了场景照常清掉。
//
VOID
MINIMAP_Hold(
   VOID
);

//
// 事件对象的触发脚本要跑了：给东西的对象（宝物点）从这一刻起就给保留期，
// 这样开箱子的动画、延迟、提示框期间副屏都不会黑。
//
VOID
MINIMAP_NoteTrigger(
   WORD           wEventObjectID
);

//
// 商店：副屏显示当前选中的道具（图标、名称、说明、价格、拥有数、金钱）。
// fSelling 为 TRUE 表示在卖（价格按一半算）。离开商店时调 MINIMAP_ShopLeave()。
//
VOID
MINIMAP_ShopItem(
   WORD           wObjectID,
   BOOL           fSelling
);

VOID
MINIMAP_ShopLeave(
   VOID
);

//
// 副屏上的点按，坐标是副屏位图的像素。没有命中按钮就什么都不做。
//
VOID
MINIMAP_Tap(
   int             x,
   int             y
);

//
// 战斗副屏的法术快捷按钮：副屏上点了当前行动角色的某个法术时先记下来，
// 由 uibattle.c 的选指令阶段取走并发动。取走即清空；返回 TRUE 表示有请求。
//
BOOL
MINIMAP_BattleTakeMagic(
   int            *piParty,
   WORD           *pwMagic
);

//
// 小地图快捷键。返回 TRUE 表示这个键被小地图吃掉了。
//
BOOL
MINIMAP_Key(
   int             iKeycode
);

//
// 右摇杆缩放：iDelta > 0 放大一档（上推），iDelta < 0 缩小一档（下推）。
// 小地图当前没显示（菜单、战斗等）时不动设置，返回 FALSE。
//
BOOL
MINIMAP_Zoom(
   int             iDelta
);

//
// 副屏开着（有小地图可看）时为 TRUE。
//
BOOL
MINIMAP_Active(
   VOID
);

//
// 平台侧（android_jni.cpp）：开 / 关副屏、推一帧、取回副屏上的点按。
// 桌面端没有副屏，这几个函数在 minimap.c 里另有实现（环境变量导出 BMP，调试用）。
//
#if defined(__ANDROID__)
//
// 有没有能开 Presentation 的副屏；有的话给出它的像素尺寸（按旋转后的实际显示方向）。
//
BOOL
PAL_MinimapPlatformSize(
   int            *piWidth,
   int            *piHeight
);

//
// 开副屏。pPixels 是 ARGB8888 的整幅位图（iWidth * iHeight * 4 字节），平台侧包成
// direct ByteBuffer 交给 Java，之后每帧推 PAL_MinimapPlatformPresent()。
//
BOOL
PAL_MinimapPlatformOpen(
   int             iWidth,
   int             iHeight,
   void           *pPixels
);

VOID
PAL_MinimapPlatformPresent(
   VOID
);

VOID
PAL_MinimapPlatformClose(
   VOID
);

int
PAL_MinimapPlatformPollTaps(
   int            *pXY,        // 成对的 x、y
   int             iMaxPairs
);
#endif

PAL_C_LINKAGE_END

#endif
