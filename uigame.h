/* -*- mode: c; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// Copyright (c) 2009-2011, Wei Mingzhi <whistler_wmz@users.sf.net>.
// Copyright (c) 2011-2026, SDLPAL development team.
// All rights reserved.
//
// This file is part of SDLPAL.
//
// SDLPAL is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License, version 3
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

#ifndef UIGAME_H
#define UIGAME_H

#include "common.h"
#include "ui.h"

PAL_C_LINKAGE_BEGIN

VOID
PAL_DrawOpeningMenuBackground(
   VOID
);

INT
PAL_OpeningMenu(
   VOID
);

INT
PAL_SaveSlotMenu(
   WORD        wDefaultSlot,
   BOOL        fSaveMenu
);

WORD
PAL_TripleMenu(
   WORD  wThirdWord
);

BOOL
PAL_ConfirmMenu(
   VOID
);

BOOL
PAL_SwitchMenu(
   BOOL      fEnabled
);

VOID
PAL_InGameMagicMenu(
   VOID
);

VOID
PAL_InGameMenu(
   VOID
);

VOID
PAL_PlayerStatus(
   VOID
);

WORD
PAL_ItemUseMenu(
   WORD           wItemToUse
);

VOID
PAL_BuyMenu(
   WORD           wStoreNum
);

VOID
PAL_SellMenu(
   VOID
);

VOID
PAL_EquipItemMenu(
   WORD           wItem
);

VOID
PAL_QuitGame(
   VOID
);

//
// 快速存档 / 读档（手柄 L1 / R1、键盘 F5 / F9）：直接存 / 读指定槽位，不弹菜单。
// 读档时那个槽还没有存档就什么都不做。
//
VOID
PAL_QuickSaveGame(
   int         iSaveSlot
);

VOID
PAL_QuickLoadGame(
   int         iSaveSlot
);

//
// 切换地图自动存档：每帧检查（PAL_StartFrame），场景或地图号变了就自动存到独立的自动存档槽（6 号槽，不占 1–5 号）。
// 新游戏 / 读档初始化时调 PAL_AutoSaveReset，刚进游戏的那张图不算切换。
//
VOID
PAL_AutoSaveReset(
   VOID
);

VOID
PAL_AutoSaveOnMapChange(
   VOID
);

PAL_C_LINKAGE_END

#endif
