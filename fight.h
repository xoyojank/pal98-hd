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

#ifndef FIGHT_H
#define FIGHT_H

#include "common.h"

//
// Information of a single-target support magic (healing, revive, buff, cure),
// extracted from its success script.
//
#define MAX_SUPPORT_CURE_KINDS 8

typedef struct tagSUPPORT_MAGIC_INFO
{
   INT  iHealAmount;                     // positive HP restored per cast
   BOOL fRevive;                         // revive a dead party member
   WORD wReviveStrength;                 // revive strength (higher = better)
   BOOL fStatus;                         // set a status (buff/debuff) on the target
   WORD wStatusID;
   WORD wStatusRound;
   BOOL fRemoveStatus;                   // remove a status from the target
   WORD wRemoveStatusID;
   BOOL fCurePoison;                     // cure poison
   WORD wCurePoisonLevel;                // 0 = no level limit
   WORD rgwCurePoisonKinds[MAX_SUPPORT_CURE_KINDS];
   INT  nCurePoisonKinds;
} SUPPORT_MAGIC_INFO;

PAL_C_LINKAGE_BEGIN

VOID
PAL_GetSupportMagicInfo(
   WORD               wMagicObjectID,
   SUPPORT_MAGIC_INFO *pInfo
);

INT
PAL_BattleSelectAutoTargetFrom(
   INT
);

BOOL
PAL_IsPlayerDying(
   WORD
);

BOOL
PAL_IsPlayerHealthy(
   WORD     wPlayerRole
);

INT
PAL_BattleSelectAutoTarget(
   VOID
);

INT
FIGHT_DetectMagicTargetChange(
   WORD wMagicNum,
   INT  sTarget
);

INT
PAL_BattleEstimateMagicDamage(
   WORD     wPlayerRole,
   WORD     wMagicObjectID,
   INT     *piRawTotal
);

INT
PAL_BattleSelectSupportMagicTarget(
   WORD     wMagicObjectID,
   WORD     wCurPlayerIndex
);

INT
PAL_BattleSelectAttackMagicTarget(
   WORD     wMagicObjectID,
   WORD     wCurPlayerIndex
);

SHORT
PAL_CalcPhysicalAttackDamage(
   WORD     wAttackStrength,
   WORD     wDefense,
   WORD     wAttackResistance
);

#ifndef PAL_CLASSIC

VOID
PAL_UpdateTimeChargingUnit(
   VOID
);

FLOAT
PAL_GetTimeChargingSpeed(
   WORD           wDexterity
);

#endif

VOID
PAL_BattleUpdateFighters(
   VOID
);

VOID
PAL_BattlePlayerCheckReady(
   VOID
);

VOID
PAL_BattleStartFrame(
   VOID
);

VOID
PAL_BattleCommitAction(
   BOOL         fRepeat
);

VOID
PAL_BattlePlayerPerformAction(
   WORD         wPlayerIndex
);

VOID
PAL_BattleEnemyPerformAction(
   WORD         wEnemyIndex
);

VOID
PAL_BattleShowPlayerPreMagicAnim(
   WORD         wPlayerIndex,
   BOOL         fSummon
);

VOID
PAL_BattleDelay(
   WORD       wDuration,
   WORD       wObjectID,
   BOOL       fUpdateGesture
);

VOID
PAL_BattleStealFromEnemy(
   WORD           wTarget,
   WORD           wStealRate
);

VOID
PAL_BattleSimulateMagic(
   SHORT      sTarget,
   WORD       wMagicObjectID,
   WORD       wBaseDamage
);

PAL_C_LINKAGE_END

#endif
