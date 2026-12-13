/*
 * RetreatTask.cpp
 *
 *  Created on: Jan 18, 2015
 *      Author: rlcevg
 */

#include "task/RetreatTask.h"
#include "map/ThreatMap.h"
#include "map/InfluenceMap.h"
#include "module/BuilderManager.h"
#include "module/EconomyManager.h"
#include "module/FactoryManager.h"
#include "resource/MetalManager.h"
#include "setup/SetupManager.h"
#include "terrain/path/PathFinder.h"
#include "terrain/path/QueryPathSingle.h"
#include "terrain/path/QueryCostMap.h"
#include "terrain/TerrainManager.h"
#include "unit/action/DGunAction.h"
#include "unit/action/MoveAction.h"
#include "unit/action/FightAction.h"
#include "CircuitAI.h"
#include "task/builder/CombatTask.h"  // [SAFE RADIUS]
#include "util/Utils.h"

#include "AISCommands.h"
#include <cstdio>  // [CLOAK LOG] - REMOVE BEFORE UPSTREAM
#include <cstdlib>  // [CLOAK TEST] - REMOVE BEFORE UPSTREAM
#include <cstring>  // batch17o6
#include <map>  // batch17o6
#include <string>  // batch17o6
#include <algorithm>  // batch17o6
#include "Log.h"  // batch17o6

namespace circuit {

using namespace springai;

bool BarbCommEscape(CCircuitAI* c, AIFloat3* pos);  // batch17o [COMM ESCAPE] in CombatTask.cpp
static bool BarbOffRT(const CCircuitAI* c, const char* name)  // batch17o6: set = off; "ai3,ai5" = off for those AIs
{
	const char* v = getenv(name);
	if (v == nullptr) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	return (std::string(",") + v + ",").find(",ai" + std::to_string(c->GetSkirmishAIId()) + ",") != std::string::npos;
}
// batch17o6 [COMM HEAL] health a retreating commander must reach before it goes back to work
static float BarbCommHealHp(CCircuitAI* c, CCircuitUnit* unit, int frame)
{
	CCircuitDef* cdef = unit->GetCircuitDef();
	if (BarbOffRT(c, "BARB_NO_COMM_HEAL")) {
		return cdef->GetRetreat();
	}
	struct SHeal {
		int frame = 0;
		float hp = 0.f;
	};
	static std::map<int, SHeal> heals;  // unit id -> last time its health rose
	SHeal& h = heals[unit->GetId()];
	const float hp = unit->GetHealthPercent();
	if ((hp > h.hp + 0.02f) || (frame - h.frame > FRAMES_PER_SEC * 600)) {
		h.hp = hp;
		h.frame = frame;
	} else if (hp < h.hp) {
		h.hp = hp;  // took damage: a new baseline, the 60 s clock keeps running
	}
	if (frame - h.frame > FRAMES_PER_SEC * 60) {
		return cdef->GetRetreat();  // nobody is repairing it: don't wait forever
	}
	const char* v = getenv("BARB_COMM_HEAL_HP");
	return std::max(cdef->GetRetreat(), (v != nullptr) ? (float)atof(v) : 0.85f);
}

CRetreatTask::CRetreatTask(ITaskModule* mgr, int timeout)
		: IUnitTask(mgr, Priority::NORMAL, Type::RETREAT, timeout)
		, repairer(nullptr)
{
}

CRetreatTask::~CRetreatTask()
{
}

void CRetreatTask::ClearRelease()
{
	costQuery = nullptr;
	IUnitTask::ClearRelease();
}

// [CLOAK] Cloak only when energy income alone pays for moving cloak and energy is not stalling
static bool CanAffordCloak(CCircuitAI* circuit, CCircuitDef* cdef)
{
	if (getenv("BARB_NO_CLOAK_FIX") != nullptr) {  // [CLOAK TEST] A/B switch - REMOVE BEFORE UPSTREAM
		return true;
	}
	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	return !economyMgr->IsEnergyStalling() && (cdef->GetCloakCost() <= economyMgr->GetAvgEnergyIncome());
}

void CRetreatTask::AssignTo(CCircuitUnit* unit)
{
	IUnitTask::AssignTo(unit);

	if (unit->HasDGun()) {
		unit->PushDGunAct(new CDGunAction(unit, unit->GetDGunRange() * 0.9f));
	}

	CCircuitAI* circuit = manager->GetCircuit();
	CCircuitDef* cdef = unit->GetCircuitDef();
	TRY_UNIT(circuit, unit,
		unit->CmdSetFireState(cdef->IsAttrRetHold() ? CCircuitDef::FireType::HOLD : CCircuitDef::FireType::OPEN);
	)
	if (cdef->IsAttrBoost()) {
		unit->SetTaskFrame(circuit->GetLastFrame());  // avoid UnitIdle on find_pad
		const int frame = circuit->GetLastFrame() + FRAMES_PER_SEC * 60;
		TRY_UNIT(circuit, unit,
			if (cdef->IsPlane()) {
				unit->CmdFindPad(frame);
			}
			unit->CmdManualFire(UNIT_COMMAND_OPTION_ALT_KEY, frame);
		)
		return;
	}

	int squareSize = circuit->GetPathfinder()->GetSquareSize();
	ITravelAction* travelAction;
	if (cdef->IsAttrRetFight()) {
		travelAction = new CFightAction(unit, squareSize);
	} else {
		travelAction = new CMoveAction(unit, squareSize);
	}
	unit->PushTravelAct(travelAction);
	unit->SetAllowedToJump(cdef->IsAbleToJump() && !cdef->IsAttrNoJump());

	if (unit->GetCircuitDef()->IsAbleToCloak()) {
		if (CanAffordCloak(circuit, cdef)) {  // [CLOAK]
			TRY_UNIT(manager->GetCircuit(), unit,
				unit->CmdCloak(true);
				unit->CmdSetFireState(CCircuitDef::FireType::RETURN);
			)
		} else {
			fprintf(stderr, "[CLOAK LOG] ai=%d frame=%d skip cloak: cost=%.0f income=%.0f\n", circuit->GetSkirmishAIId(),
					circuit->GetLastFrame(), cdef->GetCloakCost(), circuit->GetEconomyManager()->GetAvgEnergyIncome());  // [CLOAK LOG] - REMOVE BEFORE UPSTREAM
		}
	}

	// Mobile repair
	if (!cdef->IsAbleToFly() && !unit->IsAttrNoRepair()) {
		circuit->GetBuilderManager()->Enqueue(TaskB::Repair(IBuilderTask::Priority::HIGH, unit));
	}
}

void CRetreatTask::RemoveAssignee(CCircuitUnit* unit)
{
	IUnitTask::RemoveAssignee(unit);
	if (units.empty()) {
		manager->DoneTask(this);
	}

	TRY_UNIT(manager->GetCircuit(), unit,
		unit->CmdSetFireState(unit->GetCircuitDef()->GetFireState());
	)
}

void CRetreatTask::Start(CCircuitUnit* unit)
{
	if ((unit->GetTravelAct() == nullptr) || unit->GetTravelAct()->IsFinished()) {
		return;
	}

	if (!IsQueryReady(unit)) {
		return;
	}

	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	CPathFinder* pathfinder = circuit->GetPathfinder();
	const AIFloat3& startPos = unit->GetPos(frame);
	AIFloat3 endPos;
	float range;

	if (unit->GetTravelAct()->GetPath() == nullptr) {
		std::shared_ptr<CPathInfo> pPath = std::make_shared<CPathInfo>();
		pPath->PushPos(startPos, pathfinder);
		unit->GetTravelAct()->SetPath(pPath);
	}

	bool isNoEndPos = true;
	if (repairer != nullptr) {
		endPos = repairer->GetPos(frame);
		isNoEndPos = circuit->GetInflMap()->GetInfluenceAt(endPos) < INFL_EPS;
		if (!isNoEndPos) {
			range = pathfinder->GetSquareSize();
		}
	}
	if (isNoEndPos) {
		CFactoryManager* factoryMgr = circuit->GetFactoryManager();
		endPos = factoryMgr->GetClosestHaven(unit);
		if (!geom::is_valid(endPos)) {
			endPos = circuit->GetSetupManager()->GetBasePos();

			// Check home safety, find new one otherwise
			if (circuit->GetInflMap()->GetInfluenceAt(endPos) < INFL_SAFE) {
				circuit->GetSetupManager()->FindNewBase(unit);
				endPos = circuit->GetSetupManager()->GetBasePos();
			}
		}
		range = factoryMgr->GetAssistRange() * 0.6f + pathfinder->GetSquareSize();
	}

	if (unit->GetCircuitDef()->IsRoleComm()) {  // [SAFE RADIUS] commander retreats only within its safe radius of base
		const AIFloat3& homePos = circuit->GetSetupManager()->GetBasePos();
		if (endPos.SqDistance2D(homePos) > SQUARE(CCombatTask::GetCommSafeRadius(circuit, unit))) {
			endPos = homePos;
		}
		AIFloat3 escPos;  // batch17o [COMM ESCAPE] base overrun: run to the escape point instead of home
		if (BarbCommEscape(circuit, &escPos)) {
			endPos = escPos;
			range = pathfinder->GetSquareSize() * 4;
		}
	}

//	const float minThreat = circuit->GetThreatMap()->GetUnitThreat(unit) * 0.125f;
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathSingleQuery(
			unit, circuit->GetThreatMap(),
			startPos, endPos, range/*, nullptr, minThreat*/);
	pathQueries[unit] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyPath(static_cast<const CQueryPathSingle*>(query));
	});
}

void CRetreatTask::Update()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	bool isExecute = (++updCount % 2 == 0);
	auto assignees = units;
	for (CCircuitUnit* unit : assignees) {
		const float healthPerc = unit->GetHealthPercent();
		bool isRepaired = unit->HasShield()
				? (healthPerc > 0.98f) && unit->IsShieldCharged(circuit->GetSetupManager()->GetFullShield())
				: healthPerc > 0.98f;

		CCircuitDef* cdef = unit->GetCircuitDef();
		// [CLOAK] drop cloak once energy can no longer sustain it
		if (isExecute && cdef->IsAbleToCloak() && unit->GetUnit()->IsCloaked() && !CanAffordCloak(circuit, cdef)) {
			TRY_UNIT(circuit, unit,
				unit->CmdCloak(false);
			)
			fprintf(stderr, "[CLOAK LOG] ai=%d frame=%d drop cloak: cost=%.0f income=%.0f\n", circuit->GetSkirmishAIId(),
					frame, cdef->GetCloakCost(), circuit->GetEconomyManager()->GetAvgEnergyIncome());  // [CLOAK LOG] - REMOVE BEFORE UPSTREAM
		}
		const bool escaping = cdef->IsRoleComm() && BarbCommEscape(circuit, nullptr);  // batch17o
		const float barbHeal = cdef->IsRoleComm() ? BarbCommHealHp(circuit, unit, frame) : cdef->GetRetreat();  // batch17o6
		if (cdef->IsRoleComm() && isExecute && (healthPerc < 0.98f) && !BarbOffRT(circuit, "BARB_NO_COMM_HEAL")
			&& (circuit->GetInflMap()->GetEnemyInflAt(unit->GetPos(frame)) < INFL_EPS))
		{
			circuit->GetBuilderManager()->Enqueue(TaskB::Repair(IBuilderTask::Priority::NOW, unit));  // batch17o6 one per unit (deduped)
		}
		if (isRepaired && !unit->IsDisarmed(frame) && !escaping) {
			if (cdef->IsRoleComm()) {
				circuit->LOG("[COMM HEAL] ai=%d t=%d:%02d released hp=%.2f (repaired)", circuit->GetSkirmishAIId(), frame / 1800,
						frame % 1800 / 30, healthPerc);
			}
			Recovered(unit);
		} else if (unit->IsForceUpdate(frame) || isExecute) {
			Start(unit);
		} else if ((circuit->GetBindedRole(cdef->GetMainRole()) == ROLE_TYPE(BUILDER))
			&& (!cdef->IsRoleComm() || ((healthPerc >= barbHeal) && !escaping))  // batch17o; batch17o6 heal line
			&& (circuit->GetInflMap()->GetEnemyInflAt(unit->GetPos(frame)) < INFL_EPS))
		{
			if (cdef->IsRoleComm()) {
				circuit->LOG("[COMM HEAL] ai=%d t=%d:%02d released hp=%.2f line=%.2f", circuit->GetSkirmishAIId(), frame / 1800,
						frame % 1800 / 30, healthPerc, barbHeal);
			}
			Recovered(unit);
		}
	}
}

void CRetreatTask::Finish()
{
	Cancel();
}

void CRetreatTask::Cancel()
{
	if (repairer != nullptr) {
		IUnitTask* repairerTask = repairer->GetTask();
		repairerTask->GetManager()->AbortTask(repairerTask);
	}
}

void CRetreatTask::OnUnitIdle(CCircuitUnit* unit)
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();

	CCircuitDef* cdef = unit->GetCircuitDef();
	if (cdef->IsAbleToFly()) {
		// NOTE: unit considered idle after boost and find_pad
		if (State::REGROUP == state) {
			state = State::ROAM;
			return;
		}
		if (unit->GetTravelAct() != nullptr) {
			unit->GetTravelAct()->StateFinish();
		}

		unit->SetTaskFrame(frame);  // avoid UnitIdle on find_pad
		TRY_UNIT(circuit, unit,
			unit->CmdFindPad(frame + FRAMES_PER_SEC * 60);
		)
		state = State::REGROUP;
		return;
	}

	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	AIFloat3 haven = (repairer != nullptr) ? repairer->GetPos(frame) : factoryMgr->GetClosestHaven(unit);
	if (!geom::is_valid(haven)) {
		haven = circuit->GetSetupManager()->GetBasePos();
	}
	if (cdef->IsRoleComm()) {  // [SAFE RADIUS] same rule while moving to the haven
		const AIFloat3& homePos = circuit->GetSetupManager()->GetBasePos();
		if (haven.SqDistance2D(homePos) > SQUARE(CCombatTask::GetCommSafeRadius(circuit, unit))) {
			haven = homePos;
		}
		AIFloat3 escPos;  // batch17o [COMM ESCAPE]
		if (BarbCommEscape(circuit, &escPos)) {
			haven = escPos;
		}
	}

	const float maxDist = factoryMgr->GetAssistRange();
	const AIFloat3& unitPos = unit->GetPos(frame);
	if (unitPos.SqDistance2D(haven) > SQUARE(maxDist)) {
		// TODO: push MoveAction into unit? to avoid enemy fire
		TRY_UNIT(circuit, unit,
			unit->CmdMoveTo(haven, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 1);
		)
		// TODO: Add fail counter?
	} else {
		if ((circuit->GetBindedRole(cdef->GetMainRole()) == ROLE_TYPE(BUILDER))
			&& (circuit->GetBuilderManager()->GetWorkerCount() <= 2))
		{
			Recovered(unit);
			return;
		}

		// TODO: push WaitAction into unit
		if (/*cdef->GetDef()->IsAbleToAssist() || */cdef->IsAbleToRepair()) {
			AIFloat3 pos = unitPos;
			if (unit->GetUnit()->IsCloaked()) {
				pos += AIFloat3(SQUARE_SIZE * 2, 0, SQUARE_SIZE * 2);  // don't move, but assist if required
				CTerrainManager::CorrectPosition(pos);
			} else {
				const float size = SQUARE_SIZE * 16;
				CTerrainManager* terrainMgr = circuit->GetTerrainManager();
				float centerX = terrainMgr->GetTerrainWidth() / 2;
				float centerZ = terrainMgr->GetTerrainHeight() / 2;
				pos.x += (pos.x > centerX) ? size : -size;
				pos.z += (pos.z > centerZ) ? size : -size;
				AIFloat3 oldPos = pos;
				CTerrainManager::CorrectPosition(pos);
				if (oldPos.SqDistance2D(pos) > SQUARE_SIZE * SQUARE_SIZE) {
					pos = unitPos;
					pos.x += (pos.x > centerX) ? -size : size;
					pos.z += (pos.z > centerZ) ? -size : size;
				}
				CTerrainManager::TerrainPredicate predicate = [unitPos](const AIFloat3& p) {
					return unitPos.SqDistance2D(p) > SQUARE(SQUARE_SIZE * 8);
				};
				AIFloat3 freePos = terrainMgr->FindBuildSite(cdef, pos, maxDist, UNIT_NO_FACING, predicate, true);
//				AIFloat3 freePos = terrainMgr->FindSpringBuildSite(cdef, pos, maxDist, UNIT_NO_FACING, predicate);
				pos = geom::is_valid(freePos) ? freePos : pos;
			}
			TRY_UNIT(circuit, unit,
//				unit->CmdPriority(0);
				unit->CmdPatrolTo(pos);
			)
		}

		if (unit->GetTravelAct() != nullptr) {
			unit->GetTravelAct()->StateFinish();
		}
		state = State::REGROUP;
	}
}

void CRetreatTask::OnUnitDamaged(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	if (State::REGROUP != state) {
		return;
	}
	state = State::ROAM;

	if (unit->GetTravelAct() == nullptr) {
		// NOTE: IsAttrBoost units don't get travel action on AssignTo
		int squareSize = manager->GetCircuit()->GetPathfinder()->GetSquareSize();
		CCircuitDef* cdef = unit->GetCircuitDef();
		ITravelAction* travelAction;
		if (cdef->IsAttrRetFight()) {
			travelAction = new CFightAction(unit, squareSize);
		} else {
			travelAction = new CMoveAction(unit, squareSize);
		}
		unit->PushTravelAct(travelAction);
		unit->SetAllowedToJump(cdef->IsAbleToJump() && !cdef->IsAttrNoJump());
	}
	unit->GetTravelAct()->StateActivate();

	Start(unit);
}

void CRetreatTask::OnUnitDestroyed(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	RemoveAssignee(unit);
}

void CRetreatTask::CheckRepairer(CCircuitUnit* newRep)
{
	CCircuitUnit* unit = *units.begin();
	if (unit->GetCircuitDef()->IsRoleComm()) {
		return;
	}

	if ((costQuery != nullptr) && (costQuery->GetState() != IPathQuery::State::READY)) {  // not ready
		return;
	}

	CCircuitAI* circuit = manager->GetCircuit();
	const AIFloat3& startPos = unit->GetPos(circuit->GetLastFrame());

	CPathFinder* pathfinder = circuit->GetPathfinder();
	costQuery = pathfinder->CreateCostMapQuery(
			unit, circuit->GetThreatMap(), startPos);

	CCircuitUnit::Id newRepId = newRep->GetId();
	pathfinder->RunQuery(circuit->GetScheduler().get(), costQuery, [this, newRepId](const IPathQuery* query) {
		CCircuitUnit* newRep = this->ValidateNewRepairer(query, newRepId);
		if (newRep != nullptr) {
			this->ApplyCostMap(static_cast<const CQueryCostMap*>(query), newRep);
		}
	});
}

void CRetreatTask::Dead()
{
	costQuery = nullptr;
	IUnitTask::Dead();
}

void CRetreatTask::Recovered(CCircuitUnit* unit)
{
	TRY_UNIT(manager->GetCircuit(), unit,
		if (unit->GetCircuitDef()->IsAbleToCloak()
			&& unit->GetCircuitDef()->GetCloakCost() > manager->GetCircuit()->GetEconomyManager()->GetAvgEnergyIncome() * 0.1f)
		{
			unit->CmdCloak(false);
		}
		unit->CmdSetFireState(unit->GetCircuitDef()->GetFireState());
	)

	RemoveAssignee(unit);
}

void CRetreatTask::ApplyPath(const CQueryPathSingle* query)
{
	const std::shared_ptr<CPathInfo>& pPath = query->GetPathInfo();
	CCircuitUnit* unit = query->GetUnit();

	if (pPath->posPath.empty()) {
		pPath->PushPos(query->GetEndPos(), manager->GetCircuit()->GetPathfinder());
	}
	unit->GetTravelAct()->SetPath(pPath);
}

CCircuitUnit* CRetreatTask::ValidateNewRepairer(const IPathQuery* query, int newRepId) const
{
	CCircuitUnit* newRep = manager->GetCircuit()->GetTeamUnit(newRepId);
	if (newRep == nullptr) {
		return nullptr;
	}
	if (newRep->GetTask()->GetType() != IUnitTask::Type::BUILDER) {
		return nullptr;
	}
	IBuilderTask* taskB = static_cast<IBuilderTask*>(newRep->GetTask());
	if ((taskB->GetBuildType() != IBuilderTask::BuildType::REPAIR) || (taskB->GetTarget() != query->GetUnit())) {
		return nullptr;
	}
	return newRep;
}

void CRetreatTask::ApplyCostMap(const CQueryCostMap* query, CCircuitUnit* newRep)
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	CPathFinder* pathfinder = circuit->GetPathfinder();
	CCircuitUnit* unit = query->GetUnit();
	AIFloat3 endPos;
	float range;

	bool isRepairer = (repairer != nullptr);
	if (isRepairer) {
		endPos = repairer->GetPos(frame);
		range = pathfinder->GetSquareSize();
	} else {
		CFactoryManager* factoryMgr = circuit->GetFactoryManager();
		endPos = factoryMgr->GetClosestHaven(unit);
		if (!geom::is_valid(endPos)) {
			endPos = circuit->GetSetupManager()->GetBasePos();
		}
		range = factoryMgr->GetAssistRange() * 0.6f + pathfinder->GetSquareSize();
	}

	float prevCost = query->GetCostAt(endPos, range);
	if (isRepairer && repairer->GetCircuitDef()->IsMobile()) {
		prevCost /= 2;
	}

	endPos = unit->GetPos(frame);
	float nextCost = query->GetCostAt(endPos, range);
	if (unit->GetCircuitDef()->IsMobile()) {
		nextCost /= 2;
	}

	if (prevCost > nextCost) {
		SetRepairer(newRep);
	}
}

} // namespace circuit
