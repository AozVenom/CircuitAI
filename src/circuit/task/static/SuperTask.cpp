/*
 * SuperTask.cpp
 *
 *  Created on: Aug 12, 2016
 *      Author: rlcevg
 */

#include "task/static/SuperTask.h"
#include "task/fighter/SquadTask.h"
#include "map/InfluenceMap.h"
#include "module/MilitaryManager.h"
#include "unit/enemy/EnemyUnit.h"
#include "map/MapManager.h"  // batch17u
#include "Log.h"  // batch17u
#include <string>  // batch17u
#include <map>  // batch17u2
#include <vector>  // batch17u2
#include <algorithm>  // batch17u2
#include <cstdlib>  // batch17u2
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "util/Utils.h"

#include "spring/SpringMap.h"

#include "AISCommands.h"
#include "Lua.h"

#include <format>

namespace circuit {

// batch17u2 [NUKE TARGET] spots each AI nuked recently: (position, frame)
static std::map<int, std::vector<std::pair<springai::AIFloat3, int>>> barbNukeSpots;
static std::map<int, std::vector<std::pair<springai::AIFloat3, int>>> barbNukeCovered;  // batch17u4 strikes into cover
static std::map<int, bool> barbNukeLastCovered;  // batch17u4: silo unit id -> its current target is under cover
static std::map<int, std::vector<std::pair<springai::AIFloat3, int>>> barbNukeStruck;  // batch17u5 launch spots, kept 20 min

using namespace springai;

#define TARGET_DELAY	(FRAMES_PER_SEC * 10)

CSuperTask::CSuperTask(ITaskModule* mgr)
		: IFighterTask(mgr, IFighterTask::FightType::SUPER, 1.f)
		, targetFrame(0)
		, targetPos(-RgtVector)
		, isTargetOverride(false)
{
}

CSuperTask::~CSuperTask()
{
}

bool CSuperTask::CanAssignTo(CCircuitUnit* unit) const
{
	return false;
}

void CSuperTask::RemoveAssignee(CCircuitUnit* unit)
{
	IFighterTask::RemoveAssignee(unit);
	if (units.empty()) {
		manager->AbortTask(this);
	}
}

void CSuperTask::Start(CCircuitUnit* unit)
{
	const int frame = manager->GetCircuit()->GetLastFrame();
	targetFrame = frame - TARGET_DELAY;
	position = unit->GetPos(frame);
}

void CSuperTask::Update()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	CCircuitUnit* unit = *units.begin();

	if (unit->Blocker() != nullptr) {
		return;  // Do not interrupt current action
	}

	CCircuitDef* cdef = unit->GetCircuitDef();
	if (cdef->IsHoldFire()) {
		if (targetFrame + (cdef->GetReloadTime() + TARGET_DELAY) > frame) {
			if ((State::ENGAGE == state) && (targetFrame + TARGET_DELAY <= frame)) {
				TRY_UNIT(circuit, unit,
					unit->CmdStop();
				)
				state = State::ROAM;
			}
			return;
		}
	} else if (targetFrame + TARGET_DELAY > frame) {
		return;
	}

	if (isTargetOverride) {
		ExecuteAttack(unit);
		return;
	}

	CInfluenceMap* inflMap = circuit->GetInflMap();
	CMilitaryManager* militaryMgr = circuit->GetMilitaryManager();
	const float maxSqRange = SQUARE(cdef->GetMaxRange());
	const float sqAoe = SQUARE(cdef->GetAoe() * 1.25f);
	float cost = 0.f;
	int groupIdx = -1;
	const std::array<const std::set<IFighterTask*>*, 3> avoidTasks = {  // NOTE: ISquadTask only
		&militaryMgr->GetTasks(IFighterTask::FightType::ATTACK),
		&militaryMgr->GetTasks(IFighterTask::FightType::AH),
		&militaryMgr->GetTasks(IFighterTask::FightType::AA),
	};
	auto isTargetValid = [&avoidTasks, frame, sqAoe, inflMap, circuit](const CEnemyManager::SEnemyGroup& group) {
		// Ally influence and own tasks avoidance
		if (inflMap->GetInfluenceAt(group.pos) > -INFL_EPS) {
			return false;
		}
		for (const std::set<IFighterTask*>* tasks : avoidTasks) {
			for (const IFighterTask* task : *tasks) {
				const AIFloat3& leaderPos = static_cast<const ISquadTask*>(task)->GetLeaderPos(frame);
				if (leaderPos.SqDistance2D(group.pos) < sqAoe) {
					return false;
				}
			}
		}
		for (const ICoreUnit::Id eId : group.units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if (enemy == nullptr) {
				continue;
			}
			CCircuitDef* edef = enemy->GetCircuitDef();
			// NOTE: groups are created by leader, ignore flags could be different
			if ((edef == nullptr) || !circuit->GetCircuitDef(edef->GetId())->IsIgnore()) {
				return true;
			}
		}
		return false;
	};

	const std::vector<CEnemyManager::SEnemyGroup>& groups = circuit->GetEnemyManager()->GetEnemyGroups();
	// batch17u [NUKE TARGET]: nukes skip targets inside known enemy anti-nuke cover; a commander makes a group worth 3x
	const std::string barbName(cdef->GetDef()->GetName());
	const bool barbNuke = (barbName == "armsilo") || (barbName == "corsilo");
	std::vector<std::pair<AIFloat3, float>> barbCover;
	if (barbNuke) {
		for (const auto& kv : circuit->GetMapManager()->GetHostileUnits()) {
			const CCircuitDef* ed = kv.second->GetCircuitDef();
			if ((ed == nullptr) || kv.second->IsDead()) {
				continue;
			}
			const std::string en(ed->GetDef()->GetName());
			const float r = ((en == "armamd") || (en == "corfmd")) ? 2000.f : (en == "cormabm") ? 1750.f : (en == "armscab") ? 1400.f : 0.f;
			if (r > 0.f) {
				barbCover.push_back({kv.second->GetPos(), r + 100.f});
			}
		}
	}
	auto barbCovered = [&barbCover](const AIFloat3& p) {
		for (const auto& cv : barbCover) {
			if (p.SqDistance2D(cv.first) < SQUARE(cv.second)) {
				return true;
			}
		}
		return false;
	};
	const char* barbMinV = getenv("BARB_NUKE_MIN");  // batch17u2
	const int barbStock = barbNuke ? unit->GetUnit()->GetStockpile() : 0;  // batch17u4: a filling silo lowers the bar
	const float barbMin = ((barbMinV != nullptr) ? (float)atof(barbMinV) : 3000.f)
			* ((barbStock >= 5) ? (1.f / 3.f) : (barbStock >= 3) ? (2.f / 3.f) : 1.f);
	std::vector<std::pair<AIFloat3, int>>& barbCovHits = barbNukeCovered[circuit->GetSkirmishAIId()];
	barbCovHits.erase(std::remove_if(barbCovHits.begin(), barbCovHits.end(),
			[frame](const std::pair<AIFloat3, int>& s) { return frame - s.second > FRAMES_PER_SEC * 300; }), barbCovHits.end());
	auto barbCovOk = [barbStock, barbMin, &barbCovHits](const CEnemyManager::SEnemyGroup& g) {
		if ((barbStock < 5) || (g.roleCosts[ROLE_TYPE(STATIC)] < barbMin)) {
			return false;  // only a full-ish silo, and only at confirmed buildings
		}
		int n = 0;
		for (const auto& h : barbCovHits) {
			n += (g.pos.SqDistance2D(h.first) < SQUARE(2500.f)) ? 1 : 0;
		}
		return n < 2;
	};
	std::vector<std::pair<AIFloat3, int>>& barbStruck = barbNukeStruck[circuit->GetSkirmishAIId()];  // batch17u5
	barbStruck.erase(std::remove_if(barbStruck.begin(), barbStruck.end(),
			[frame](const std::pair<AIFloat3, int>& s) { return frame - s.second > FRAMES_PER_SEC * 1200; }), barbStruck.end());
	auto barbGhost = [&barbStruck](CEnemyInfo* e) {  // batch17u5: a building we nuked and have not seen since
		if (e->GetCircuitDef()->IsMobile() || e->IsInRadarOrLOS()) {
			return false;
		}
		for (const auto& s : barbStruck) {
			if ((e->GetPos().SqDistance2D(s.first) < SQUARE(900.f)) && (e->GetData()->GetLastSeen() < s.second + FRAMES_PER_SEC * 90)) {
				return true;
			}
		}
		return false;
	};
	std::vector<std::pair<AIFloat3, int>>& barbSpots = barbNukeSpots[circuit->GetSkirmishAIId()];
	barbSpots.erase(std::remove_if(barbSpots.begin(), barbSpots.end(),
			[frame](const std::pair<AIFloat3, int>& s) { return frame - s.second > FRAMES_PER_SEC * 240; }), barbSpots.end());
	auto barbWorth = [barbNuke, barbMin, &barbSpots, &barbGhost, circuit](const CEnemyManager::SEnemyGroup& g) {  // batch17u5
		if (!barbNuke) {
			return g.cost;
		}
		for (const auto& s : barbSpots) {
			if (g.pos.SqDistance2D(s.first) < SQUARE(800.f)) {
				return 0.f;  // nuked here lately
			}
		}
		float known = 0.f;
		for (const ICoreUnit::Id eId : g.units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if ((enemy == nullptr) || (enemy->GetCircuitDef() == nullptr)) {
				continue;
			}
			const CCircuitDef* ed = enemy->GetCircuitDef();
			if ((ed->IsMobile() && !enemy->IsInRadarOrLOS()) || barbGhost(enemy)) {
				continue;  // batch17u4: stale position of something that moves; batch17u5: or a building we nuked unseen since
			}
			const float w = ed->IsRoleComm() ? (enemy->IsInLOS() ? 2.f : 0.f) : (!ed->IsMobile() ? 1.5f : 0.5f);
			known += enemy->GetCost() * w;
		}
		if (known < barbMin) {
			return 0.f;  // radar blips / cheap stuff: not worth a 1000-metal, 125k-energy missile
		}
		return known;
	};
	if (cdef->IsHoldFire() || (State::ROAM == state)) {
		for (unsigned i = 0; i < groups.size(); ++i) {
			const CEnemyManager::SEnemyGroup& group = groups[i];
			if ((cost >= barbWorth(group)) || (position.SqDistance2D(group.pos) >= maxSqRange)
				|| (barbNuke && barbCovered(group.pos) && !barbCovOk(group))) {  // batch17u4
				continue;  // batch17u
			}
			if (isTargetValid(group)) {
				cost = barbWorth(group);
				groupIdx = i;
			}
		}
	} else {
		// TODO: Use WeaponDef::GetTurnRate() for turn-delay weight
		const AIFloat3& targetVec = (targetPos - position).Normalize2D();
		for (unsigned i = 0; i < groups.size(); ++i) {
			const CEnemyManager::SEnemyGroup& group = groups[i];
			if (position.SqDistance2D(group.pos) >= maxSqRange) {
				continue;
			}
			const AIFloat3& newVec = (group.pos - position).Normalize2D();
			const float angleMod = M_PI / (2.f * (std::acos(targetVec.dot2D(newVec)) + 1e-2f));
			if ((cost >= barbWorth(group) * angleMod) || (barbNuke && barbCovered(group.pos) && !barbCovOk(group))) {  // batch17u4
				continue;  // batch17u
			}
			if (isTargetValid(group)) {
				cost = barbWorth(group);
				groupIdx = i;
			}
		}
	}
	const float maxCost = cdef->IsAttrStock() ? cdef->GetWeaponDef()->GetCostM() : cdef->GetCostM() * 0.01f;

	if ((groupIdx < 0) || (cost < maxCost)) {
		TRY_UNIT(circuit, unit,
			unit->CmdStop();
		)
		SetTarget(nullptr);
		targetFrame = frame;
		return;
	}

	const AIFloat3& grPos = groups[groupIdx].pos;
	CEnemyInfo* bestTarget = nullptr;
	if (cdef->IsAttrStock() && barbNuke) {  // batch17u3 [NUKE AIM] most valuable identified unit of the group
		barbNukeLastCovered[unit->GetId()] = barbCovered(grPos);  // batch17u4
		float best = 0.f;
		for (const ICoreUnit::Id eId : groups[groupIdx].units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if ((enemy == nullptr) || (enemy->GetCircuitDef() == nullptr) || (position.SqDistance2D(enemy->GetPos()) >= maxSqRange)) {
				continue;
			}
			const CCircuitDef* ed = enemy->GetCircuitDef();
			if ((ed->IsMobile() && !enemy->IsInRadarOrLOS()) || (ed->IsRoleComm() && !enemy->IsInLOS()) || barbGhost(enemy)) {
				continue;  // batch17u4: no stale aim points; batch17u5: no ghost buildings
			}
			bool recent = false;  // batch17u4: cooldown on the aim point itself
			for (const auto& sp : barbSpots) {
				recent = recent || (enemy->GetPos().SqDistance2D(sp.first) < SQUARE(800.f));
			}
			if (recent) {
				continue;
			}
			const float v = enemy->GetCost() * (ed->IsRoleComm() ? 2.f : !ed->IsMobile() ? 1.5f : 0.5f);
			if (v > best) {
				best = v;
				bestTarget = enemy;
			}
		}
	} else if (cdef->IsAttrStock()) {
		float minSqDist = std::numeric_limits<float>::max();
		for (const ICoreUnit::Id eId : groups[groupIdx].units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if (enemy == nullptr) {
				continue;
			}
			CCircuitDef* edef = enemy->GetCircuitDef();
			// NOTE: groups are created by leader, ignore flags could be different
			if ((edef != nullptr) && circuit->GetCircuitDef(edef->GetId())->IsIgnore()) {
				continue;
			}
			const float sqDist = grPos.SqDistance2D(enemy->GetPos());
			if ((minSqDist > sqDist) && (position.SqDistance2D(enemy->GetPos()) < maxSqRange)) {
				minSqDist = sqDist;
				bestTarget = enemy;
			}
		}
	} else {
		float maxCost = 0.f;
		for (const ICoreUnit::Id eId : groups[groupIdx].units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if (enemy == nullptr) {
				continue;
			}
			CCircuitDef* edef = enemy->GetCircuitDef();
			// NOTE: groups are created by leader, ignore flags could be different
			if ((edef != nullptr) && circuit->GetCircuitDef(edef->GetId())->IsIgnore()) {
				continue;
			}
			if ((maxCost < enemy->GetCost()) && (position.SqDistance2D(enemy->GetPos()) < maxSqRange)) {
				maxCost = enemy->GetCost();
				bestTarget = enemy;
			}
		}
	}
	SetTarget(bestTarget);
	if (GetTarget() != nullptr) {
		targetPos = GetTarget()->GetPos();
		targetPos.y = circuit->GetMap()->GetElevationAt(targetPos.x, targetPos.z);

		ExecuteAttack(unit);
	}
}

void CSuperTask::SetTargetPos(const AIFloat3& pos)
{
	SetTarget(nullptr);
	targetFrame = 0;
	isTargetOverride = geom::is_valid(pos);
	if (isTargetOverride) {
		targetPos = pos;
		targetPos.y = manager->GetCircuit()->GetMap()->GetElevationAt(pos.x, pos.z);
	}
}

void CSuperTask::ExecuteAttack(CCircuitUnit* unit)
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();

	bool isFiring = !unit->GetCircuitDef()->IsAttrStock() || (unit->GetUnit()->GetStockpile() > 0);
	{
		const std::string un(unit->GetCircuitDef()->GetDef()->GetName());
		if (isFiring && ((un == "armsilo") || (un == "corsilo"))) {  // batch17u [NUKE TARGET] log each launch
			barbNukeSpots[circuit->GetSkirmishAIId()].push_back({targetPos, frame});  // batch17u2
			barbNukeStruck[circuit->GetSkirmishAIId()].push_back({targetPos, frame});  // batch17u5
			const bool cov = barbNukeLastCovered[unit->GetId()];  // batch17u4
			if (cov) {
				barbNukeCovered[circuit->GetSkirmishAIId()].push_back({targetPos, frame});
			}
			circuit->LOG("[NUKE] ai=%d t=%d:%02d FIRE %s at (%.0f,%.0f) target=%s stock=%d", circuit->GetSkirmishAIId(), frame / 1800,
					frame % 1800 / 30, cov ? "covered" : "uncovered", targetPos.x, targetPos.z,
					(GetTarget() != nullptr) && (GetTarget()->GetCircuitDef() != nullptr) ? GetTarget()->GetCircuitDef()->GetDef()->GetName() : "ground",
					unit->GetUnit()->GetStockpile());
		}
	}
	std::string cmd = isFiring ? "ai_super_fire:" : "ai_super_intention:";
	cmd += std::format("{}/{}/{}", unit->GetId(), int(targetPos.x), int(targetPos.z));
	circuit->GetLua()->CallRules(cmd.c_str(), cmd.size());

	TRY_UNIT(circuit, unit,
		if (!isTargetOverride && GetTarget()->IsInRadarOrLOS() && !circuit->IsCheating()) {
			unit->GetUnit()->Attack(GetTarget()->GetUnit(), UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		} else {
			unit->CmdAttackGround(targetPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		}
	)
	targetFrame = frame;
	state = State::ENGAGE;
}

} // namespace circuit
