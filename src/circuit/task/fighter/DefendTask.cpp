/*
 * DefendTask.cpp
 *
 *  Created on: Feb 12, 2016
 *      Author: rlcevg
 */

#include "task/fighter/DefendTask.h"
#include "map/InfluenceMap.h"
#include "map/ThreatMap.h"
#include "module/MilitaryManager.h"
#include "setup/SetupManager.h"
#include "terrain/TerrainManager.h"
#include "terrain/path/PathFinder.h"
#include "terrain/path/QueryPathSingle.h"
#include "terrain/path/QueryPathMulti.h"
#include "unit/action/FightAction.h"
#include "unit/action/MoveAction.h"
#include "unit/action/SupportAction.h"
#include "unit/enemy/EnemyUnit.h"
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "task/builder/CombatTask.h"  // [HOME RESERVE]
#include "util/Utils.h"

#include "spring/SpringMap.h"

#include "OOAICallback.h"
#include "AISCommands.h"
#include <cstdlib>  // batch18a
#include "unit/enemy/EnemyManager.h"  // batch17A [ATTACK DECIDE]
#include "Log.h"  // batch17A
#include <map>  // batch17A
#include <cstdlib>  // batch17A
#include <cstring>  // batch17A
#include <string>  // batch17A
#include <algorithm>  // batch17A

namespace circuit {

using namespace springai;
using namespace terrain;

// [HOME RESERVE] Picks which units of this home group stay home: the leader first, then
// non-raiders, then raiders, until the value at home reaches CCombatTask::GetHomeReserve().target.
static void SelectHomeReserve(CCircuitAI* circuit, CMilitaryManager* militaryMgr, const IFighterTask* self,
		const std::set<CCircuitUnit*>& units, CCircuitUnit* leader, std::set<CCircuitUnit*>& keep)
{
	const CCombatTask::SHomeReserve r = CCombatTask::GetHomeReserve(circuit);

	float homeCost = 0.f;
	for (const IFighterTask* t : militaryMgr->GetTasks(IFighterTask::FightType::DEFEND)) {
		if (t == self) {
			continue;
		}
		for (CCircuitUnit* u : t->GetAssignees()) {
			homeCost += u->GetCircuitDef()->GetCostM();
		}
	}
	std::vector<CCircuitUnit*> order;
	if (leader != nullptr) {
		order.push_back(leader);
	}
	for (CCircuitUnit* u : units) {
		if ((u != leader) && !u->GetCircuitDef()->IsRoleRaider()) {
			order.push_back(u);
		}
	}
	for (CCircuitUnit* u : units) {
		if ((u != leader) && u->GetCircuitDef()->IsRoleRaider()) {
			order.push_back(u);
		}
	}
	for (CCircuitUnit* u : order) {
		const float cost = u->GetCircuitDef()->GetCostM();
		if (homeCost + cost * 0.5f > r.target) {  // round to the nearest unit, don't overshoot
			break;
		}
		keep.insert(u);
		homeCost += cost;
	}
}

// batch17A [ATTACK DECIDE] a home army that has been strong enough for a reachable target for 45 s goes out
float BarbWaveDefenceAt(CCircuitAI* c, const AIFloat3& pos);  // batch17A: AttackTask.cpp (17y4 defence count)
static std::map<const void*, int> barbStrongSince;  // defend task -> frame it first qualified
static std::map<int, int> barbDecideLog;  // ai -> frame of the last [ATTACK WAIT] line
static bool BarbAdOff(const CCircuitAI* c)  // set = off; "ai3,ai5" = off for those AIs
{
	const char* v = getenv("BARB_NO_ATTACK_DECIDE");
	if (v == nullptr) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	const std::string list = std::string(",") + v + ",";
	return list.find(",ai" + std::to_string(c->GetSkirmishAIId()) + ",") != std::string::npos;
}
static float BarbAdEnv(const char* name, float def)
{
	const char* v = getenv(name);
	return (v != nullptr) ? (float)atof(v) : def;
}
static bool BarbAttackDecide(CCircuitAI* c, const void* t, size_t nUnits, CCircuitUnit* leader,
		float power, float threshold, bool engaged)
{
	if (BarbAdOff(c) || (leader == nullptr)) {
		return false;
	}
	const int frame = c->GetLastFrame();
	const int ai = c->GetSkirmishAIId();
	const float minPow = BarbAdEnv("BARB_ATTACK_MIN_POWER", 120.f);
	const float need = BarbAdEnv("BARB_ATTACK_RATIO", 1.3f);
	const size_t minUnits = (size_t)std::max(1.f, BarbAdEnv("BARB_ATTACK_MIN_UNITS", 6.f));
	const char* why = nullptr;
	float home = 0.f;
	float maxRatio = 0.f;
	float tgtDef = 0.f;
	float tgtDist = -1.f;
	AIFloat3 tgtPos = -RgtVector;
	int clusters = 0;
	if (frame < FRAMES_PER_SEC * 60 * BarbAdEnv("BARB_ATTACK_MIN_T", 6.f)) {
		why = "early";
	} else if (engaged) {
		why = "engaged";
	} else if ((nUnits < minUnits) || (power < minPow)) {
		why = "small";
	} else {
		home = BarbWaveDefenceAt(c, c->GetSetupManager()->GetBasePos());
		if (home > 0.5f * power) {
			why = "home";
		} else {
			CTerrainManager* tm = c->GetTerrainManager();
			SArea* area = leader->GetArea();
			const AIFloat3& from = leader->GetPos(frame);
			for (const CEnemyManager::SEnemyGroup& g : c->GetEnemyManager()->GetEnemyGroups()) {
				if (g.units.empty() || (g.cost <= 0.f)) {
					continue;  // nothing known there worth hitting
				}
				if (!tm->CanMoveToPos(area, g.pos)) {
					continue;  // other island / behind lava
				}
				++clusters;
				const float def = std::max(1.f, BarbWaveDefenceAt(c, g.pos));
				const float ratio = power / def;
				maxRatio = std::max(maxRatio, ratio);
				if (ratio < need) {
					continue;
				}
				const float d = from.distance2D(g.pos);
				if ((tgtDist < 0.f) || (d < tgtDist)) {
					tgtDist = d;
					tgtDef = def;
					tgtPos = g.pos;
				}
			}
			if (tgtDist < 0.f) {
				why = "strong";
			}
		}
	}
	auto it = barbStrongSince.find(t);
	float held = 0.f;
	if (why == nullptr) {
		if (it == barbStrongSince.end()) {
			it = barbStrongSince.emplace(t, frame).first;
		}
		held = (float)(frame - it->second) / FRAMES_PER_SEC;
		if (held >= BarbAdEnv("BARB_ATTACK_WAIT_S", 45.f)) {
			c->LOG("[ATTACK DECIDE] ai=%d t=%d:%02d GO units=%d power=%.0f threshold=%.0f target=(%.0f,%.0f) dist=%.0f defence=%.0f ratio=%.2f home=%.0f held=%.0fs",
					ai, frame / 1800, frame % 1800 / 30, (int)nUnits, power, threshold, tgtPos.x, tgtPos.z, tgtDist, tgtDef,
					power / std::max(1.f, tgtDef), home, held);
			barbStrongSince.erase(it);
			return true;
		}
		why = "wait";
	} else if (it != barbStrongSince.end()) {
		barbStrongSince.erase(it);
	}
	int& last = barbDecideLog[ai];
	if ((strcmp(why, "early") != 0) && (frame - last >= FRAMES_PER_SEC * 120)) {
		last = frame;
		c->LOG("[ATTACK WAIT] ai=%d t=%d:%02d why=%s units=%d power=%.0f threshold=%.0f home=%.0f clusters=%d bestRatio=%.2f held=%.0fs",
				ai, frame / 1800, frame % 1800 / 30, why, (int)nUnits, power, threshold, home, clusters, maxRatio, held);
	}
	return false;
}

// batch17A2 [ATTACK GATHER] judge and send the home army as one: BARb keeps it in many small defend tasks
static bool BarbGatherOff(const CCircuitAI* c)  // set = off; "ai3,ai5" = off for those AIs
{
	const char* v = getenv("BARB_NO_ATTACK_GATHER");
	if (v == nullptr) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	const std::string list = std::string(",") + v + ",";
	return list.find(",ai" + std::to_string(c->GetSkirmishAIId()) + ",") != std::string::npos;
}
static bool BarbIsHomeAttackGroup(const IFighterTask* t)
{
	return (t->GetFightType() == IFighterTask::FightType::DEFEND)
		&& (static_cast<const CDefendTask*>(t)->GetPromote() == IFighterTask::FightType::ATTACK);
}
static bool BarbAttackDecideHome(CCircuitAI* c, CMilitaryManager* mm, const void* t, size_t nUnits, CCircuitUnit* leader,
		float power, float threshold, bool engaged)
{
	if (!BarbGatherOff(c)) {
		nUnits = 0;
		power = 0.f;
		for (const IFighterTask* d : mm->GetTasks(IFighterTask::FightType::DEFEND)) {
			if (BarbIsHomeAttackGroup(d)) {
				nUnits += d->GetAssignees().size();
				power += d->GetAttackPower();
			}
		}
	}
	return BarbAttackDecide(c, t, nUnits, leader, power, threshold, engaged);
}
// returns true if self still has units afterwards (it may have been emptied and aborted otherwise)
static bool BarbGatherHome(CCircuitAI* c, CMilitaryManager* mm, CDefendTask* self)
{
	std::vector<IFighterTask*> groups;
	for (IFighterTask* d : mm->GetTasks(IFighterTask::FightType::DEFEND)) {
		if (BarbIsHomeAttackGroup(d)) {
			groups.push_back(d);
		}
	}
	const CCombatTask::SHomeReserve r = CCombatTask::GetHomeReserve(c);
	float homeCost = 0.f;  // other home groups (raider groups etc.) already count as home value
	for (const IFighterTask* d : mm->GetTasks(IFighterTask::FightType::DEFEND)) {
		if (!BarbIsHomeAttackGroup(d)) {
			for (CCircuitUnit* u : d->GetAssignees()) {
				homeCost += u->GetCircuitDef()->GetCostM();
			}
		}
	}
	std::vector<CCircuitUnit*> order;
	for (int pass = 0; pass < 2; ++pass) {  // non-raiders first, raiders last
		for (IFighterTask* d : groups) {
			for (CCircuitUnit* u : d->GetAssignees()) {
				if (u->GetCircuitDef()->IsRoleRaider() == (pass == 1)) {
					order.push_back(u);
				}
			}
		}
	}
	std::set<CCircuitUnit*> keep;
	for (CCircuitUnit* u : order) {
		const float cost = u->GetCircuitDef()->GetCostM();
		if (homeCost + cost * 0.5f > r.target) {
			break;
		}
		keep.insert(u);
		homeCost += cost;
	}
	bool selfStays = false;
	for (CCircuitUnit* u : self->GetAssignees()) {
		if (keep.find(u) != keep.end()) {
			selfStays = true;
			break;
		}
	}
	IFighterTask* attack = mm->Enqueue(TaskF::Common(IFighterTask::FightType::ATTACK));
	int moved = 0;
	float movedPower = 0.f;
	for (CCircuitUnit* u : order) {  // copy: AssignTask edits the groups (an emptied one is aborted, deleted later)
		if (keep.find(u) == keep.end()) {
			movedPower += u->GetCircuitDef()->GetPower();
			mm->AssignTask(u, attack);
			++moved;
		}
	}
	const int frame = c->GetLastFrame();
	c->LOG("[ATTACK GATHER] ai=%d t=%d:%02d tasks=%d moved=%d kept=%d power=%.0f reserveTarget=%.0f",
			c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, (int)groups.size(), moved, (int)keep.size(), movedPower, r.target);
	return selfStays;
}
// batch17A2 [ARMY LOG] where the combat units are (measurement only)
static std::map<int, int> barbArmyLog;  // ai -> frame of the last line
static void BarbArmyLog(CCircuitAI* c, CMilitaryManager* mm, float threshold)
{
	if (getenv("BARB_NO_ARMY_LOG") != nullptr) {
		return;
	}
	const int frame = c->GetLastFrame();
	int& last = barbArmyLog[c->GetSkirmishAIId()];
	if ((last != 0) && (frame - last < FRAMES_PER_SEC * 120)) {
		return;
	}
	last = frame;
	int homeT = 0, homeU = 0, bigU = 0, raidHomeU = 0, atkT = 0, atkU = 0, raidT = 0, raidU = 0, otherU = 0;
	float homeP = 0.f, bigP = 0.f, raidHomeP = 0.f, atkP = 0.f, raidP = 0.f, otherP = 0.f;
	for (int i = 0; i < static_cast<int>(IFighterTask::FightType::_SIZE_); ++i) {
		const IFighterTask::FightType ft = static_cast<IFighterTask::FightType>(i);
		for (const IFighterTask* t : mm->GetTasks(ft)) {
			const int n = (int)t->GetAssignees().size();
			const float p = t->GetAttackPower();
			if (BarbIsHomeAttackGroup(t)) {
				++homeT;
				homeU += n;
				homeP += p;
				if (p > bigP) {
					bigP = p;
					bigU = n;
				}
			} else if (ft == IFighterTask::FightType::DEFEND) {
				raidHomeU += n;
				raidHomeP += p;
			} else if (ft == IFighterTask::FightType::ATTACK) {
				++atkT;
				atkU += n;
				atkP += p;
			} else if (ft == IFighterTask::FightType::RAID) {
				++raidT;
				raidU += n;
				raidP += p;
			} else {
				otherU += n;
				otherP += p;
			}
		}
	}
	c->LOG("[ARMY LOG] ai=%d t=%d:%02d homeT=%d homeU=%d homeP=%.0f bigU=%d bigP=%.0f raidHomeU=%d raidHomeP=%.0f atkT=%d atkU=%d atkP=%.0f raidT=%d raidU=%d raidP=%.0f otherU=%d otherP=%.0f thr=%.0f",
			c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, homeT, homeU, homeP, bigU, bigP, raidHomeU, raidHomeP,
			atkT, atkU, atkP, raidT, raidU, raidP, otherU, otherP, threshold);
}

CDefendTask::CDefendTask(ITaskModule* mgr, const AIFloat3& position,
						 FightType check, FightType promote, float maxPower, float powerMod)
		: ISquadTask(mgr, FightType::DEFEND, powerMod)
		, check(check)
		, promote(promote)
		, maxPower(maxPower * powerMod)
{
	this->position = position;
}

CDefendTask::~CDefendTask()
{
	barbStrongSince.erase(this);  // batch17A
}

bool CDefendTask::CanAssignTo(CCircuitUnit* unit) const
{
	return (attackPower < maxPower) && (static_cast<CDefendTask*>(unit->GetTask())->GetPromote() == promote);
}

void CDefendTask::AssignTo(CCircuitUnit* unit)
{
	ISquadTask::AssignTo(unit);
	CCircuitDef* cdef = unit->GetCircuitDef();
	highestRange = std::max(highestRange, cdef->GetLosRadius());

	if (cdef->IsRoleSupport() && (leader != unit)) {
		unit->PushBack(new CSupportAction(unit));
	}

	int squareSize = manager->GetCircuit()->GetPathfinder()->GetSquareSize();
	ITravelAction* travelAction;
	if (cdef->IsAttrSiege()) {
		travelAction = new CFightAction(unit, squareSize);
	} else {
		travelAction = new CMoveAction(unit, squareSize);
	}
	unit->PushTravelAct(travelAction);
	travelAction->StateWait();
	unit->SetAllowedToJump(cdef->IsAbleToJump() && cdef->IsAttrJump());
}

void CDefendTask::RemoveAssignee(CCircuitUnit* unit)
{
	ISquadTask::RemoveAssignee(unit);
	if (leader == nullptr) {
		manager->AbortTask(this);
	}
}

void CDefendTask::Start(CCircuitUnit* unit)
{
	CCircuitAI* circuit = manager->GetCircuit();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	AIFloat3 pos = geom::get_radial_pos(position, SQUARE_SIZE * 32);
	CTerrainManager::CorrectPosition(pos);
	AIFloat3 freePos = terrainMgr->FindBuildSite(unit->GetCircuitDef(), pos, 300.0f, UNIT_NO_FACING, true);
//	AIFloat3 freePos = terrainMgr->FindSpringBuildSite(unit->GetCircuitDef(), pos, 300.0f, UNIT_NO_FACING);
	pos = geom::is_valid(freePos) ? freePos : pos;

	TRY_UNIT(circuit, unit,
		unit->CmdFightTo(pos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, circuit->GetLastFrame() + FRAMES_PER_SEC * 60);
		unit->CmdWantedSpeed(NO_SPEED_LIMIT);
	)
}

void CDefendTask::Update()
{
	++updCount;

	/*
	 * Promote task if possible
	 */
	if ((updCount % 32 == 1) && (getenv("BARB_HOLD_ARMY") == nullptr)) {  // batch18a: BARB_HOLD_ARMY keeps armies home
		CMilitaryManager* militaryMgr = static_cast<CMilitaryManager*>(manager);
		const bool barbGo = (attackPower < maxPower) && militaryMgr->GetTasks(check).empty()  // batch17A [ATTACK DECIDE]
				&& (promote == IFighterTask::FightType::ATTACK)
				&& BarbAttackDecideHome(manager->GetCircuit(), militaryMgr, this, units.size(), leader, attackPower, maxPower, state == State::ENGAGE);  // batch17A2
		BarbArmyLog(manager->GetCircuit(), militaryMgr, maxPower);  // batch17A2
		if (barbGo && !BarbGatherOff(manager->GetCircuit())) {  // batch17A2 [ATTACK GATHER] send the home army as one
			if (!BarbGatherHome(manager->GetCircuit(), militaryMgr, this)) {
				return;  // all our units left: RemoveAssignee() aborted this task
			}
		} else if ((attackPower >= maxPower) || !militaryMgr->GetTasks(check).empty() || barbGo) {
			std::set<CCircuitUnit*> keep;  // [HOME RESERVE] these stay home in this task
			SelectHomeReserve(manager->GetCircuit(), militaryMgr, this, units, leader, keep);
			// [SURVIVAL FIRST] Exposed (crowded/central) spawn: no raiding parties before minute 8 - raiders
			// stay home as defenders. Scouting is separate (one cheap scout, config "scout") and not affected.
			if (promote == IFighterTask::FightType::RAID) {
				const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(manager->GetCircuit());
				if (hs.exposed && (manager->GetCircuit()->GetLastFrame() < FRAMES_PER_SEC * 60 * 8)) {
					keep.insert(units.begin(), units.end());
				}
			}
			if (keep.size() < units.size()) {
				IFighterTask* task = militaryMgr->Enqueue(TaskF::Common(promote));
				decltype(units) tmpUnits = units;
				for (CCircuitUnit* unit : tmpUnits) {
					if (keep.find(unit) == keep.end()) {
						manager->AssignTask(unit, task);
					}
				}
			}
			if (keep.empty()) {
//				manager->DoneTask(this);  // NOTE: RemoveAssignee() will abort task
				return;
			}
		}
	}

	/*
	 * Merge tasks if possible
	 */
if (leader == nullptr) { return; }  // batch17m crash fix
	ISquadTask* task = GetMergeTask();
	if (task != nullptr) {
		task->Merge(this);
		units.clear();
		manager->AbortTask(this);
		return;
	}

	/*
	 * No regroup
	 */
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	bool isExecute = (updCount % 16 == 2);
	if (!isExecute) {
		for (CCircuitUnit* unit : units) {
			isExecute |= unit->IsForceUpdate(frame);
		}
		if (!isExecute) {
			return;
		}
	} else {
		ISquadTask::Update();
		if (leader == nullptr) {  // task aborted
			return;
		}
	}

	/*
	 * Update target
	 */
	const bool isTargetsFound = FindTarget();

	const AIFloat3& startPos = leader->GetPos(frame);
	state = State::ROAM;
	if ((GetTarget() != nullptr) || isTargetsFound) {
		const float slack = (circuit->GetInflMap()->GetAllyDefendInflAt(position) > INFL_EPS) ? 500.f : 300.f;
		if (position.SqDistance2D(startPos) < SQUARE(highestRange + slack)) {
			state = State::ENGAGE;
			Attack(frame);
			return;
		}
	}

	if (!IsQueryReady(leader)) {
		return;
	}

	if (!isTargetsFound) {  // enemyPositions.empty()
		FallbackFrontPos();
		return;
	}

	CThreatMap* threatMap = circuit->GetThreatMap();
	const float eps = threatMap->GetSquareSize() * 2.f;
	const float pathRange = std::max(highestRange - eps, eps);

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathMultiQuery(
			leader, threatMap,
			startPos, pathRange, enemyPositions);
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyTargetPath(static_cast<const CQueryPathMulti*>(query));
	});
}

void CDefendTask::Merge(ISquadTask* task)
{
	CCircuitAI* circuit = manager->GetCircuit();
	int frame = circuit->GetLastFrame();
	const AIFloat3& leadPos = leader->GetPos(frame);
	frame += FRAMES_PER_SEC * 60;

	const std::set<CCircuitUnit*>& rookies = task->GetAssignees();
	for (CCircuitUnit* unit : rookies) {
		unit->SetTask(this);

		TRY_UNIT(circuit, unit,
			unit->CmdFightTo(leadPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame);
		)
	}
	units.insert(rookies.begin(), rookies.end());
	maxPower = std::max(maxPower, static_cast<CDefendTask*>(task)->GetMaxPower());
	attackPower += task->GetAttackPower();
	const std::set<CCircuitUnit*>& sh = task->GetShields();
	shields.insert(sh.begin(), sh.end());

	const std::map<float, std::set<CCircuitUnit*>>& rangers = task->GetRangeUnits();
	for (const auto& kv : rangers) {
		rangeUnits[kv.first].insert(kv.second.begin(), kv.second.end());
	}
}

bool CDefendTask::FindTarget()
{
	CCircuitAI* circuit = manager->GetCircuit();
	CMap* map = circuit->GetMap();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CThreatMap* threatMap = circuit->GetThreatMap();
	CInfluenceMap* inflMap = circuit->GetInflMap();
	const AIFloat3& pos = leader->GetPos(circuit->GetLastFrame());
	SArea* area = leader->GetArea();
	CCircuitDef* cdef = leader->GetCircuitDef();
	const float maxPower = attackPower * powerMod;
	const float weaponRange = cdef->GetMaxRange() * 0.9f;
	const int canTargetCat = cdef->GetTargetCategory();
	const int noChaseCat = cdef->GetNoChaseCategory();

	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	const float baseRange = circuit->GetMilitaryManager()->GetBaseDefRange();
	const float sqBaseRange = SQUARE(baseRange);

	CEnemyInfo* bestTarget = nullptr;
	float minSqDist = std::numeric_limits<float>::max();

	SetTarget(nullptr);  // make adequate enemy->GetTasks().size()
	enemyPositions.clear();
	threatMap->SetThreatType(leader);
	const CCircuitAI::EnemyInfos& enemies = circuit->GetEnemyInfos();
	for (auto& kv : enemies) {
		CEnemyInfo* enemy = kv.second;
		if (enemy->IsHidden() || (enemy->GetTasks().size() > 2)) {
			continue;
		}

		const AIFloat3& ePos = enemy->GetPos();
		if ((inflMap->GetAllyDefendInflAt(ePos) < INFL_EPS)
			|| !terrainMgr->CanMoveToPos(area, ePos))
		{
			continue;
		}

		const float sqEBDist = basePos.SqDistance2D(ePos);
		float checkPower = maxPower;
		if (sqEBDist < sqBaseRange) {
			checkPower *= 4.0f - 3.0f / baseRange * sqrtf(sqEBDist);  // 400% near base
		}
		if (checkPower <= threatMap->GetThreatAt(ePos)) {
			continue;
		}

		const float elevation = map->GetElevationAt(ePos.x, ePos.z);
		const bool IsInWater = cdef->IsPredictInWater(elevation);
		CCircuitDef* edef = enemy->GetCircuitDef();
		if (edef != nullptr) {
			if (((edef->GetCategory() & canTargetCat) == 0)
				|| ((edef->GetCategory() & noChaseCat) != 0)
				|| circuit->GetCircuitDef(edef->GetId())->IsIgnore()
				|| (edef->IsAbleToFly() && !(IsInWater ? cdef->HasSubToAir() : cdef->HasSurfToAir())))  // notAA
			{
				continue;
			}
			float elevation = map->GetElevationAt(ePos.x, ePos.z);
			if (edef->IsInWater(elevation, ePos.y)) {
				if (!(IsInWater ? cdef->HasSubToWater() : cdef->HasSurfToWater())) {  // notAW
					continue;
				}
			} else {
				if (!(IsInWater ? cdef->HasSubToLand() : cdef->HasSurfToLand())) {  // notAL
					continue;
				}
			}
			if ((ePos.y - elevation > weaponRange)
				/*|| enemy->IsBeingBuilt()*/)
			{
				continue;
			}
		} else {
			if (!(IsInWater ? cdef->HasSubToWater() : cdef->HasSurfToWater()) && (ePos.y < -SQUARE_SIZE * 5)) {  // notAW
				continue;
			}
		}

		float sqDist = pos.SqDistance2D(ePos);
		if (minSqDist > sqDist) {
			minSqDist = sqDist;
			bestTarget = enemy;
		}
		enemyPositions.push_back(ePos);
	}

	if (bestTarget != nullptr) {
		SetTarget(bestTarget);
		position = GetTarget()->GetPos();
	}
	if (enemyPositions.empty()) {
		return false;
	}

	return true;
	// Return: target, startPos=leader->pos, enemyPositions
}

void CDefendTask::ApplyTargetPath(const CQueryPathMulti* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->posPath.empty()) {
		ActivePath(lowestSpeed);
	} else {
		Fallback();
	}
}

void CDefendTask::FallbackFrontPos()
{
	CCircuitAI* circuit = manager->GetCircuit();
	circuit->GetMilitaryManager()->FillFrontPos(leader, urgentPositions);
	if (urgentPositions.empty()) {
		FallbackBasePos();
		return;
	}

	const AIFloat3& startPos = leader->GetPos(circuit->GetLastFrame());
	const float pathRange = DEFAULT_SLACK * 4;

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathMultiQuery(
			leader, circuit->GetThreatMap(),
			startPos, pathRange, urgentPositions);
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyFrontPos(static_cast<const CQueryPathMulti*>(query));
	});
}

void CDefendTask::ApplyFrontPos(const CQueryPathMulti* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->path.empty()) {
		if (pPath->path.size() > 2) {
			ActivePath();
		}
	} else {
		FallbackBasePos();
	}
}

void CDefendTask::FallbackBasePos()
{
	CCircuitAI* circuit = manager->GetCircuit();
	CSetupManager* setupMgr = circuit->GetSetupManager();

	const AIFloat3& startPos = leader->GetPos(circuit->GetLastFrame());
	const AIFloat3& endPos = setupMgr->GetBasePos();
	const float pathRange = DEFAULT_SLACK * 4;

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathSingleQuery(
			leader, circuit->GetThreatMap(),
			startPos, endPos, pathRange);
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyBasePos(static_cast<const CQueryPathSingle*>(query));
	});
}

void CDefendTask::ApplyBasePos(const CQueryPathSingle* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->path.empty()) {
		if (pPath->path.size() > 2) {
			ActivePath();
		}
	} else {
		Fallback();
	}
}

void CDefendTask::Fallback()
{
	// should never happen
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	for (CCircuitUnit* unit : units) {
		unit->GetTravelAct()->StateWait();
		TRY_UNIT(circuit, unit,
			unit->CmdFightTo(position, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
			unit->CmdWantedSpeed(lowestSpeed);
		)
	}
}

} // namespace circuit
