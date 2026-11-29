/*
 * MilitaryTask.cpp
 *
 *  Created on: Apr 10, 2020
 *      Author: rlcevg
 */

#include "task/builder/CombatTask.h"
#include "module/MilitaryManager.h"
#include "terrain/TerrainManager.h"
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "util/Utils.h"
#include "setup/SetupManager.h"  // [COMM LEASH]
#include "unit/enemy/EnemyUnit.h"  // [COMM LEASH]
#include "map/MapManager.h"  // [SAFE RADIUS]
#include "unit/CircuitDef.h"  // [SAFE RADIUS]
#include "map/OpponentHeatMap.h"  // [EXPOSURE]
#include "module/EconomyManager.h"  // [HOME RESERVE]
#include "module/BuilderManager.h"  // [COMM WATCH]
#include "task/builder/BuilderTask.h"  // [COMM WATCH]
#include "scheduler/Scheduler.h"  // [COMM WATCH]
#include <vector>  // [COMM WATCH]

#include <algorithm>  // [SAFE RADIUS]
#include <limits>  // [SAFE RADIUS]

#include <map>  // [COMM LEASH]

#include "AISCommands.h"

namespace circuit {

using namespace springai;
using namespace terrain;

CCombatTask::CCombatTask(ITaskModule* mgr, float powerMod)
		: IFighterTask(mgr, FightType::DEFEND, powerMod)
{
}

CCombatTask::~CCombatTask()
{
}

void CCombatTask::RemoveAssignee(CCircuitUnit* unit)
{
	IFighterTask::RemoveAssignee(unit);
	if (units.empty()) {
		manager->AbortTask(this);
	}
}

void CCombatTask::Start(CCircuitUnit* unit)
{
	Execute(unit);
}

void CCombatTask::Update()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();

	if ((++updCount % 2 == 0) && (frame >= lastTouched + FRAMES_PER_SEC)) {
		lastTouched = frame;
		decltype(units) tmpUnits = units;
		for (CCircuitUnit* unit : tmpUnits) {
			Execute(unit);
		}
	}
}

void CCombatTask::Execute(CCircuitUnit* unit)
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
	SetTarget(nullptr);  // make adequate enemy->GetTasks().size()
	SetTarget(FindTarget(unit, pos));

	if (GetTarget() == nullptr) {
		RemoveAssignee(unit);
		return;
	}

	if (unit->Blocker() != nullptr) {
		return;  // Do not interrupt current action
	}

	const AIFloat3& position = GetTarget()->GetPos();
	CCircuitDef* cdef = unit->GetCircuitDef();
	const float range = std::max(unit->GetUnit()->GetMaxRange(), /*unit->IsUnderWater(frame) ? cdef->GetSonarRadius() : */cdef->GetLosRadius());
	if (position.SqDistance2D(pos) < range) {
		unit->Attack(GetTarget(), GetTarget()->GetUnit()->IsCloaked(), frame + FRAMES_PER_SEC * 60);
	} else {
		const AIFloat3 velLead = GetTarget()->GetVel() * FRAMES_PER_SEC * 3;
		const AIFloat3 lead = velLead.SqLength2D() < SQUARE(300.f)
				? velLead
				: AIFloat3(AIFloat3(GetTarget()->GetVel()).Normalize2D() * 300.f);
		AIFloat3 leadPos = position + lead;
		CTerrainManager::CorrectPosition(leadPos);
		TRY_UNIT(circuit, unit,
			unit->CmdMoveTo(leadPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		)
	}
}

CEnemyInfo* CCombatTask::FindTarget(CCircuitUnit* unit, const AIFloat3& pos)
{
	CCircuitAI* circuit = manager->GetCircuit();
	CEnemyInfo* target = circuit->GetMilitaryManager()->FindBCombatTarget(unit, pos, powerMod, false);
	return IsCommLeashed(circuit, unit, target) ? nullptr : target;  // [COMM LEASH]
}

// [HOME RESERVE] per-AI base state, refreshed with the safe radius (every 2s)
struct SHomeState {
	bool exposed = false;
	float peakPressure = 0.f;  // strongest enemy force seen near base in the last 2 min
	int peakFrame = -100000;
	float defCost = 0.f;       // value of finished defenses within 1200 of base
	float armyPeak = 0.f;      // our biggest army value in the last 3 min
	int armyPeakFrame = -100000;
	float mexPeak = 0.f;       // [ECO RECOVER] most extractors we had in the last 4 min
	int mexPeakFrame = -100000;
	float mexes = 0.f;         // extractors we have now
	bool recovering = false;
};
static std::map<int, SHomeState> homeStates;

// [SAFE RADIUS] Starts tight (tighter for exposed spawns), widens with porc near base, game time and
// quiet time (no enemies at base), collapses while the base is under attack. Recomputed every 2s per AI.
float CCombatTask::GetCommSafeRadius(CCircuitAI* circuit, CCircuitUnit* unit)
{
	struct SSafe {
		int frame = -100000;
		int lastPressure = -FRAMES_PER_SEC * 120;  // start "quiet"
		float radius = 600.f;
		int anchor = -1;
	};
	static std::map<int, SSafe> states;
	SSafe& s = states[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	if (frame - s.frame >= FRAMES_PER_SEC * 2) {
		s.frame = frame;
		CSetupManager* setupMgr = circuit->GetSetupManager();
		const AIFloat3& basePos = setupMgr->GetBasePos();
		const AIFloat3& startPos = setupMgr->GetStartPos();
		const AIFloat3 center = CTerrainManager::GetTerrainCenter();
		const float maxDist = center.distance2D(AIFloat3(0.f, 0.f, 0.f));
		// [EXPOSURE] 2+ rivals with known buildings within 1600 of base = exposed (crowded spawn);
		// a central start stays exposed unless scouting finds no rival within 1600
		int rivals = 0;
		float nearestRival = -1.f, dummyPressure = 0.f;
		COpponentHeatMap* heatMap = circuit->GetMapManager()->GetHeatMap();
		if (heatMap != nullptr) {
			heatMap->GetExposure(basePos, 1600.f, 1000.f, &rivals, &nearestRival, &dummyPressure);
		}
		const bool centralStart = (maxDist > 0.f) && (1.f - startPos.distance2D(center) / maxDist >= 0.38f);
		const bool exposed = (rivals >= 2) || centralStart;

		// Pressure: known armed mobile enemies near base right now, each counted once
		float pressure = 0.f;
		for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
			const CEnemyUnit* e = ekv.second;
			if (e->IsHidden() || !e->IsInRadarOrLOS()) continue;
			const CCircuitDef* ed = e->GetCircuitDef();
			if ((ed != nullptr) && !ed->IsMobile()) continue;
			if (e->GetPos().SqDistance2D(basePos) < SQUARE(1000.f)) {
				pressure += ((ed != nullptr) && ed->IsRoleComm()) ? std::min(e->GetCost(), 300.f) : std::max(e->GetCost(), 1.f);  // [THREAT FIX] commander counts 300
			}
		}
		if (pressure > 150.f) {
			s.lastPressure = frame;
		}

		int defNear = 0, comms = 0;
		std::vector<int> commIds;  // [COMM WATCH]
		float defCost = 0.f;  // [HOME RESERVE]
		float anchorSq = std::numeric_limits<float>::max();
		s.anchor = -1;
		for (const auto& ukv : circuit->GetTeamUnits()) {
			CCircuitUnit* u = ukv.second;
			CCircuitDef* d = u->GetCircuitDef();
			if ((d == nullptr) || !u->IsFinished()) continue;
			if (d->IsRoleComm()) {
				++comms;
				commIds.push_back(u->GetId());  // [COMM WATCH]
				const float sq = u->GetPos(frame).SqDistance2D(basePos);
				if (sq < anchorSq) {
					anchorSq = sq;
					s.anchor = u->GetId();
				}
				continue;
			}
			if (!d->IsMobile() && d->IsAttacker() && (u->GetPos(frame).SqDistance2D(basePos) < SQUARE(1200.f))) {
				++defNear;
				defCost += d->GetCostM();  // [HOME RESERVE]
			}
		}

		const float minute = frame / (FRAMES_PER_SEC * 60.f);
		const float quietMin = (frame - s.lastPressure) / (FRAMES_PER_SEC * 60.f);
		float r = exposed ? 600.f : 800.f;
		r += std::min(800.f, 100.f * defNear);                      // porc near base widens it
		r += std::min(800.f, std::max(0.f, minute - 4.f) * 100.f);   // later game widens it
		if (quietMin < 1.f) {
			r = exposed ? 500.f : 600.f;                            // under attack (or just was): stay home
		} else if (quietMin < 2.f) {
			r *= 0.75f;                                             // recovering
		}
		s.radius = std::max(500.f, std::min(2500.f, r));
		// [COMM WATCH] A commander whose build/reclaim job lies outside its safe radius (the radius shrank
		// under attack after the job was given, or a reclaim job wandered off) gets a new job inside it.
		// Before: commanders died 700-1400 from base to enemy turrets/commanders while reclaiming or building.
		for (int cid : commIds) {
			CCircuitUnit* cu = circuit->GetTeamUnit(cid);
			if ((cu == nullptr) || (cu->GetTask() == nullptr) || (cu->GetTask()->GetType() != IUnitTask::Type::BUILDER)) {
				continue;
			}
			IBuilderTask* bt = static_cast<IBuilderTask*>(cu->GetTask());
			const IBuilderTask::BuildType bty = bt->GetBuildType();
			if ((bty == IBuilderTask::BuildType::FACTORY) || (bty >= IBuilderTask::BuildType::_SIZE_)) {
				continue;  // factory, or patrol/guard/combat/wait (combat has its own leash)
			}
			const float cr = ((s.anchor < 0) || (cid == s.anchor)) ? s.radius : std::min(3500.f, s.radius * 2.f);
			const AIFloat3& tp = bt->GetPosition();
			const bool farJob = geom::is_valid(tp) && (tp.SqDistance2D(basePos) > SQUARE(cr + 250.f));
			const bool isCollect = (bty == IBuilderTask::BuildType::RECLAIM) || (bty == IBuilderTask::BuildType::RESURRECT)
					|| (bty == IBuilderTask::BuildType::REPAIR);
			const bool farComm = isCollect && (cu->GetPos(frame).SqDistance2D(basePos) > SQUARE(cr + 400.f));
			if (!farJob && !farComm) {
				continue;
			}
			IUnitTask* oldTask = bt;
			circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([circuit, cid, oldTask]() {
				CCircuitUnit* unit = circuit->GetTeamUnit(cid);
				if ((unit == nullptr) || (unit->GetTask() != oldTask)) {
					return;
				}
				CBuilderManager* builderMgr = circuit->GetBuilderManager();
				IUnitTask* newTask = builderMgr->MakeTask(unit);  // the commander's task picker keeps jobs inside the radius
				if ((newTask != nullptr) && (newTask != oldTask)) {
					builderMgr->AssignTask(unit, newTask);
				}
			}), 1);
		}
		{  // [HOME RESERVE]
			SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
			h.exposed = exposed;
			h.defCost = defCost;
			if ((pressure >= h.peakPressure) || (frame - h.peakFrame > FRAMES_PER_SEC * 120)) {
				h.peakPressure = pressure;
				h.peakFrame = frame;
			}
			const float army = circuit->GetMilitaryManager()->GetArmyCost();
			if ((army >= h.armyPeak) || (frame - h.armyPeakFrame > FRAMES_PER_SEC * 180)) {
				h.armyPeak = army;
				h.armyPeakFrame = frame;
			}
			// [ECO RECOVER] [ECO TRIGGER] recovering = we lost extractors: 2+ below the most we had in the last 4 min
			// (1+ when we had 4 or fewer); ends when they are all back (or the peak ages out). Counts, not income:
			// income spikes from reclaim made every AI start "recovery" at minute 2-3.
			int mexes = 0;
			for (const auto& mkv : circuit->GetTeamUnits()) {
				CCircuitUnit* mu = mkv.second;
				CCircuitDef* md = mu->GetCircuitDef();
				if ((md != nullptr) && mu->IsFinished() && (md->GetExtractsM() > 0.f)) {
					++mexes;
				}
			}
			h.mexes = (float)mexes;
			if ((h.mexes >= h.mexPeak) || (frame - h.mexPeakFrame > FRAMES_PER_SEC * 240)) {
				h.mexPeak = h.mexes;
				h.mexPeakFrame = frame;
			}
			const float lostMex = h.mexPeak - h.mexes;
			if (!h.recovering && ((lostMex >= 2.f) || ((lostMex >= 1.f) && (h.mexPeak <= 4.f)))) {
				h.recovering = true;
			} else if (h.recovering && (lostMex <= 0.f)) {
				h.recovering = false;
			}
		}
	}
	if (unit == nullptr) {  // [HOME RESERVE] state refresh only
		return s.radius;
	}
	const bool isAnchor = (s.anchor < 0) || (unit->GetId() == s.anchor);
	return isAnchor ? s.radius : std::min(3500.f, s.radius * 2.f);
}

// [HOME RESERVE] Army value that should stay home:
//  - floor: an early-game share (exposed 40%, else 20%) that fades to 10%/5% as the economy develops
//    (8 -> 25 metal/s; game time backstop: fully faded by minute 15)
//  - rebuild: army fell below half its 3-min peak, or what hit the base was bigger than our army -> 60%
//  - threat: 1.2x the strongest enemy force seen near base in the last 2 min
//  - porc: half the value of our finished defenses near base covers part of it
//  target = max(floor - porc, threat - porc), never above 60% of the army (porc is not discounted from the rebuild floor)
CCombatTask::SHomeReserve CCombatTask::GetHomeReserve(CCircuitAI* circuit)
{
	GetCommSafeRadius(circuit, nullptr);  // refreshes the per-AI state (every 2s)
	const SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	SHomeReserve r;
	r.exposed = h.exposed;
	r.army = circuit->GetMilitaryManager()->GetArmyCost();
	r.income = circuit->GetEconomyManager()->GetAvgMetalIncome();
	const float minute = frame / (FRAMES_PER_SEC * 60.f);
	const float devEcon = std::max(0.f, std::min(1.f, (r.income - 8.f) / 17.f));
	const float devTime = std::max(0.f, std::min(1.f, (minute - 4.f) / 11.f));
	r.dev = std::max(devEcon, devTime);
	const float early = h.exposed ? ((minute < 8.f) ? 0.6f : 0.4f) : 0.2f;  // [SURVIVAL FIRST] 60% home until minute 8
	const float late = h.exposed ? 0.1f : 0.05f;
	r.floorShare = early + (late - early) * r.dev;
	const bool recentHit = (frame - h.peakFrame <= FRAMES_PER_SEC * 120);
	r.rebuild = ((h.armyPeak > 400.f) && (r.army < 0.5f * h.armyPeak))
			|| (recentHit && (h.peakPressure > 150.f) && (h.peakPressure > r.army));
	if (r.rebuild) {
		r.floorShare = 0.6f;
	}
	r.threat = recentHit ? 1.2f * h.peakPressure : 0.f;
	r.porc = 0.5f * h.defCost;
	const float floorCost = r.floorShare * r.army - (r.rebuild ? 0.f : r.porc);
	r.target = std::max(0.f, std::min(0.6f * r.army, std::max(floorCost, r.threat - r.porc)));
	return r;
}

float CCombatTask::GetEcoRecoverRadius(CCircuitAI* circuit)  // [ECO RECOVER]
{
	GetCommSafeRadius(circuit, nullptr);  // refreshes the per-AI state (every 2s)
	const SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
	if (!h.recovering || (h.mexPeak <= 0.f)) {
		return -1.f;
	}
	// 1200 with half the extractors (or fewer) left, ramping to 3000 as they come back
	const float frac = std::max(0.f, std::min(1.f, (h.mexes / h.mexPeak - 0.5f) / 0.5f));
	return 1200.f + 1800.f * frac;
}

bool CCombatTask::IsCommLeashed(CCircuitAI* circuit, CCircuitUnit* unit, CEnemyInfo* target)
{
	if ((target == nullptr) || !unit->GetCircuitDef()->IsRoleComm()) {
		return false;
	}
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	if (target->GetPos().SqDistance2D(basePos) <= SQUARE(GetCommSafeRadius(circuit, unit))) {  // [SAFE RADIUS] was COMM_LEASH
		return false;
	}
	return true;
}

} // namespace circuit
