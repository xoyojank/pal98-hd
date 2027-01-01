/* uibattle_modern.h：现代风格战斗面板（见 uibattle_modern.c 顶部说明）。 */
#ifndef UIBATTLE_MODERN_H
#define UIBATTLE_MODERN_H

#include "common.h"

PAL_C_LINKAGE_BEGIN

BOOL   PAL_ModernUI(VOID);
//
// 原版那四个菱形排布的指令图标（攻击 / 仙术 / 合击 / 其他），画在高清界面层。返回这一帧被点中的图标序号
// （没点过 -1）；iSelected < 0 表示都不高亮（选目标时）。选择与确认仍由 uibattle.c 的原版逻辑处理。
//
INT    PAL_ModernBattleIcons(const BOOL rgfValid[4], int iSelected, BOOL fInput);
VOID   PAL_ModernPlayerCard(int iIndex, int nPlayers, WORD wPlayerRole);
VOID   PAL_ModernBox(int x, int y, int w, int h);
VOID   PAL_ModernInkBoxAdd(int x, int y, int w, int h);
VOID   PAL_ModernInkBoxRemove(int x, int y, int w, int h);
VOID   PAL_ModernInkBoxClear(VOID);
BOOL   PAL_ModernInkText(int x, int y, BYTE *pbColor, BOOL *pfShadow);
VOID   PAL_ModernGridMenu(LPCWSTR lpszTitle, LPCWSTR lpszInfo, LPCWSTR *rgName, const BYTE *rgState,
                          const int *rgAmount, int n, int iSel, int nCols, LPCBITMAPRLE lpPicture,
                          LPCWSTR *rgDesc, int nDesc);
VOID   PAL_ModernDialogStart(int iFace, BYTE bLoc);
VOID   PAL_ModernDialogTitle(LPCWSTR lpszTitle);
VOID   PAL_ModernDialogNewLine(VOID);
VOID   PAL_ModernDialogPutChar(WCHAR c, BYTE bColor);
VOID   PAL_ModernDialogDraw(int iArrow);
VOID   PAL_ModernDialogPage(VOID);
VOID   PAL_ModernDialogEnd(VOID);
INT    PAL_ModernListTakeTouch(VOID);
VOID   PAL_ModernList(int x, int yBottom, int w, LPCWSTR *rgText, const BOOL *rgfValid, int n, int iSel, BOOL fCursor);
LPBYTE PAL_ModernIconRLE(int iIcon);
LPBYTE PAL_ModernDigitRLE(int d);

PAL_C_LINKAGE_END

// 触屏点选（uibattle_modern.c）
VOID   PAL_TouchTargetsClear(VOID);
VOID   PAL_TouchTargetPick(int i);
BOOL   PAL_TouchTargetTake(int *pi);
VOID   PAL_TouchTargetAdd(int x, int y, int w, int h, VOID (*fn)(int), int arg);
BOOL   PAL_TouchHitTest(float nx, float ny);
VOID   PAL_TouchHover(float nx, float ny);      // 鼠标移过：指到哪项就高亮哪项，不确认
BOOL   PAL_TouchTargetsShown(VOID);
DWORD  PAL_TouchKey(VOID);                      // 点选回调的结果当哪个键：点 = 确认，鼠标移过 = 不按键
VOID   PAL_ModernGridMenuSetTouch(VOID (*fn)(int), int base);

#endif
