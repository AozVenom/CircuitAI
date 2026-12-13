/*
 * AntiAirTask.cpp
 *
 *  Created on: Jan 6, 2016
 *      Author: rlcevg
 */

#include "Log.h"
#include "task/fighter/AntiAirTask.h"
#include "map/ThreatMap.h"
#include "module/MilitaryManager.h"
#include "setup/SetupManager.h"
#include "terrain/TerrainManager.h"
#include "terrain/path/PathFinder.h"
#include "terrain/path/QueryPathSingle.h"
#include "terrain/path/QueryPathMulti.h"
#include "unit/action/FightAction.h"
#include "unit/action/MoveAction.h"
#include "unit/enemy/EnemyUnit.h"
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include <algorithm>  // [AA LEASH]
#include <cstdlib>  // [AA LEASH]
#include "util/Utils.h"

#include "spring/SpringMap.h"

#include "AISCommands.h"

namespace circuit {

using namespace springai;
using namespace terrain;

CAntiAirTask::CAntiAirTask(ITaskModule* mgr, float powerMod)
		: ISquadTask(mgr, FightType::AA, powerMod)
{
	CCircuitAI* circuit = manager->GetCircuit();
	float x = rand() % circuit->GetTerrainManager()->GetTerrainWidth();
	float z = rand() % circuit->GetTerrainManager()->GetTerrainHeight();
	position = AIFloat3(x, circuit->GetMap()->GetElevationAt(x, z), z);
}

CAntiAirTask::~CAntiAirTask()
{
}

bool CAntiAirTask::CanAssignTo(CCircuitUnit* unit) const
{
	if (!unit->GetCircuitDef()->IsRoleAA() ||
		(unit->GetCircuitDef() != leader->GetCircuitDef()))
	{
		return false;
	}
	const int frame = manager->GetCircuit()->GetLastFrame();
	if (leader->GetPos(frame).SqDistance2D(unit->GetPos(frame)) > SQUARE(1000.f)) {
		return false;
	}
	return true;
}

void CAntiAirTask::AssignTo(CCircuitUnit* unit)
{
	ISquadTask::AssignTo(unit);

	int squareSize = manager->GetCircuit()->GetPathfinder()->GetSquareSize();
	CCircuitDef* cdef = unit->GetCircuitDef();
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

void CAntiAirTask::RemoveAssignee(CCircuitUnit* unit)
{
	ISquadTask::RemoveAssignee(unit);
	if (leader == nullptr) {
		manager->AbortTask(this);
	}
}

void CAntiAirTask::Start(CCircuitUnit* unit)
{
	if ((State::REGROUP == state) || (State::ENGAGE == state)) {
		return;
	}
	if (!pPath->posPath.empty()) {
		unit->GetTravelAct()->SetPath(pPath);
	}
}

static float BarbWallEnv(const char* k, float d)  // batch17k [AIR WALL]
{
	const char* v = getenv(k);
	return (v != nullptr) ? (float)atof(v) : d;
}

static unsigned BarbWallHash(const void* task)
{
	return (unsigned)(((size_t)task >> 4) * 2654435761u);
}

void BarbAirWallInfo(CCircuitAI* c, float* nearOut, float* closeOut, float* signAge);  // fixwin  // EnemyManager.cpp batch17o5b
int BarbEndgameLevelPub(CCircuitAI* c);  // CombatTask.cpp batch17o5b
static bool BarbAirWall(CCircuitAI* circuit, const void* task, CCircuitUnit* leader)  // batch17k: does this fighter group hold the wall now
{
	const char* wa = getenv("BARB_AIRWALL_AI");
	if (((wa != nullptr) && (atoi(wa) != circuit->GetSkirmishAIId())) || (leader == nullptr) || !leader->GetCircuitDef()->IsAbleToFly()) {
		return false;
	}
	struct SWall { int frame = -100000; float air = 0.f; bool on = false; float share = 0.6f; int onAt = -100000; };
	static std::map<int, SWall> wall;
	SWall& w = wall[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	if (frame - w.frame > FRAMES_PER_SEC * 5) {
		w.frame = frame;
		// batch17o5b: enemy air near base (6000) or an air sign in the last 3 min; fewer fighters held when ahead
		float close = 0.f, signAge = 1e9f;
		BarbAirWallInfo(circuit, &w.air, &close, &signAge);
		const bool on = (w.air >= BarbWallEnv("BARB_AIRWALL_MIN", 150.f)) || (signAge < BarbWallEnv("BARB_AIRWALL_STICKY", 180.f));
		const int lvl = BarbEndgameLevelPub(circuit);
		w.share = (close > 0.f) ? 0.6f : (lvl >= 2) ? 0.15f : (lvl == 1) ? 0.3f : 0.6f;
		if ((on != w.on) && (on || (frame - w.onAt > FRAMES_PER_SEC * 60))) {  // batch17o5c: at least 60s on
			w.on = on;
			if (on) {
				w.onAt = frame;
			}
			circuit->LOG("[AIR WALL] ai=%d t=%d:%02d %s enemyAirNear=%.0f close=%.0f signAge=%.0f share=%.2f", circuit->GetSkirmishAIId(),
					frame / 1800, frame % 1800 / 30, on ? "ON" : "OFF", w.air, close, (signAge > 1e8f) ? -1.f : signAge, w.share);
		}
	}
	const float shareEnv = BarbWallEnv("BARB_AIRWALL_SHARE", -1.f);
	if ((float)(BarbWallHash(task) % 100) >= ((shareEnv >= 0.f) ? shareEnv : w.share) * 100.f) {
		return false;
	}
	return w.on;
}

static AIFloat3 BarbAirWallPoint(CCircuitAI* circuit, const void* task, int frame)  // batch17k: next point on the ring
{
	const AIFloat3& b = circuit->GetSetupManager()->GetBasePos();
	const float R = BarbWallEnv("BARB_AIRWALL_R", 1800.f);
	const float a = 6.2831853f * (float)(((frame / (FRAMES_PER_SEC * 15)) + (int)(BarbWallHash(task) % 8)) % 8) / 8.f;
	AIFloat3 p(b.x + R * cosf(a), b.y, b.z + R * sinf(a));
	CTerrainManager::CorrectPosition(p);
	p.y = circuit->GetMap()->GetElevationAt(p.x, p.z);
	return p;
}

void CAntiAirTask::Update()
{
	++updCount;

	/*
	 * Check safety
	 */
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();

	if (State::DISENGAGE == state) {
		if (updCount % 32 == 1) {
			const float maxDist = std::max<float>(lowestRange, circuit->GetPathfinder()->GetSquareSize());
			if (position.SqDistance2D(leader->GetPos(frame)) < SQUARE(maxDist)) {
				state = State::ROAM;
			} else {
				if (IsQueryReady(leader)) {
					FallbackDisengage();
				}
				return;
			}
		} else {
			return;
		}
	}

	/*
	 * Merge tasks if possible
	 */
	ISquadTask* task = GetMergeTask();
	if (task != nullptr) {
		task->Merge(this);
		units.clear();
		manager->AbortTask(this);
		return;
	}

	/*
	 * Regroup if required
	 */
	bool wasRegroup = (State::REGROUP == state);
	bool mustRegroup = IsMustRegroup();
	if (State::REGROUP == state) {
		if (mustRegroup) {
			CCircuitAI* circuit = manager->GetCircuit();
			int frame = circuit->GetLastFrame() + FRAMES_PER_SEC * 60;
			for (CCircuitUnit* unit : units) {
				unit->GetTravelAct()->StateWait();
				TRY_UNIT(circuit, unit,
					unit->CmdFightTo(groupPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame);
				)
			}
		}
		return;
	}

	bool isExecute = (updCount % 4 == 2);
	if (!isExecute) {
		for (CCircuitUnit* unit : units) {
			isExecute |= unit->IsForceUpdate(frame);
		}
		if (!isExecute) {
			if (wasRegroup && !pPath->posPath.empty()) {
				ActivePath();
			}
			return;
		}
	}

	/*
	 * Update target
	 */
	FindTarget();

	const AIFloat3& startPos = leader->GetPos(frame);
	state = State::ROAM;
	if (GetTarget() != nullptr) {
		const float sqRange = SQUARE(lowestRange);
		if (position.SqDistance2D(startPos) < sqRange) {
			state = State::ENGAGE;
			Attack(frame);
			return;
		}
	}

	if ((GetTarget() == nullptr) && BarbAirWall(circuit, this, leader)) {  // batch17k [AIR WALL] patrol the ring instead of falling back
		position = BarbAirWallPoint(circuit, this, frame);
		const int wf = frame + FRAMES_PER_SEC * 60;
		for (CCircuitUnit* unit : units) {
			TRY_UNIT(circuit, unit,
				unit->CmdFightTo(position, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, wf);
			)
		}
		return;
	}

	if (!IsQueryReady(leader)) {
		return;
	}

	if (GetTarget() == nullptr) {
		FallbackSafePos();
		return;
	}

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathSingleQuery(
			leader, circuit->GetThreatMap(),
			startPos, position, pathfinder->GetSquareSize(), GetHitTest());
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyTargetPath(static_cast<const CQueryPathSingle*>(query));
	});
}

void CAntiAirTask::OnUnitIdle(CCircuitUnit* unit)
{
	ISquadTask::OnUnitIdle(unit);
	if ((leader == nullptr) || (State::DISENGAGE == state)) {
		return;
	}

	CCircuitAI* circuit = manager->GetCircuit();
	const float maxDist = std::max<float>(lowestRange, circuit->GetPathfinder()->GetSquareSize());
	if (position.SqDistance2D(leader->GetPos(circuit->GetLastFrame())) < SQUARE(maxDist)) {
		CTerrainManager* terrainMgr = circuit->GetTerrainManager();
		position = terrainMgr->GetRandomMovePosition(leader);
	}

	if (units.find(unit) != units.end()) {
		Start(unit);  // NOTE: Not sure if it has effect
	}
}

void CAntiAirTask::OnUnitDamaged(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	ISquadTask::OnUnitDamaged(unit, attacker);

	if ((leader == nullptr) || (State::DISENGAGE == state) ||
		((attacker != nullptr) && (attacker->GetCircuitDef() != nullptr) && attacker->GetCircuitDef()->IsAbleToFly()))
	{
		return;
	}

//	if (!IsQueryReady(unit)) {
//		return;
//	}

	CCircuitAI* circuit = manager->GetCircuit();
	const AIFloat3& startPos = leader->GetPos(circuit->GetLastFrame());
	circuit->GetMilitaryManager()->FillSafePos(leader, urgentPositions);
	const float pathRange = DEFAULT_SLACK * 4;

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathMultiQuery(
			leader, circuit->GetThreatMap(),
			startPos, pathRange, urgentPositions);
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyDamagedPath(static_cast<const CQueryPathMulti*>(query));
	});
}

NSMicroPather::HitFunc CAntiAirTask::GetHitTest() const
{
	CCircuitDef* cdef = leader->GetCircuitDef();
	if (cdef->IsAbleToFly() || cdef->IsSurfer()) {
		return nullptr;
	}
	CCircuitAI* circuit = manager->GetCircuit();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const std::vector<SSector>& sectors = terrainMgr->GetAreaData()->sector;
	const int sectorXSize = terrainMgr->GetSectorXSize();
	const AIFloat3& ePos = GetTarget()->GetPos();
	if (GetTarget()->GetCircuitDef()->IsInWater(circuit->GetMap()->GetElevationAt(ePos.x, ePos.z), ePos.y)) {
		return [&sectors, sectorXSize, cdef](int2 start, int2 end) {  // cdef->IsAmphibious()
			const float elevation = sectors[start.y * sectorXSize + start.x].minElevation;
			return cdef->IsPredictInWater(elevation) ? cdef->HasSubToWater() : cdef->HasSurfToWater();
		};
	}
	return [&sectors, sectorXSize, cdef](int2 start, int2 end) {  // cdef->IsAmphibious()
		const float elevation = sectors[start.y * sectorXSize + start.x].minElevation;
		return cdef->IsPredictInWater(elevation) ? cdef->HasSubToAir() : cdef->HasSurfToAir();
	};
}

void CAntiAirTask::FindTarget()
{
	CCircuitAI* circuit = manager->GetCircuit();
	CMap* map = circuit->GetMap();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CThreatMap* threatMap = circuit->GetThreatMap();
	const AIFloat3& pos = leader->GetPos(circuit->GetLastFrame());
	SArea* area = leader->GetArea();
	CCircuitDef* cdef = leader->GetCircuitDef();
	const int canTargetCat = cdef->GetTargetCategory();
	const int noChaseCat = cdef->GetNoChaseCategory();
	const float maxPower = attackPower * powerMod;
//	const CCircuitDef::RoleT role = cdef->GetMainRole();

	CEnemyInfo* bestTarget = nullptr;
	float minSqDist = std::numeric_limits<float>::max();

	threatMap->SetThreatType(leader);
	const bool isLeashed = (getenv("BARB_NO_AA_LEASH") == nullptr);  // [AA LEASH] guard home and the army, no map-wide chases
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	const float sqLeash = SQUARE(std::max(circuit->GetMilitaryManager()->GetBaseDefRange() * 1.2f, 1500.f));
	const bool wallUnit = BarbAirWall(circuit, this, leader);  // batch17k [AIR WALL]
	const float sqWall = SQUARE(BarbWallEnv("BARB_AIRWALL_CHASE", 2600.f));
	const CCircuitAI::EnemyInfos& enemies = circuit->GetEnemyInfos();
	for (auto& kv : enemies) {
		CEnemyInfo* enemy = kv.second;
		if (enemy->IsHidden()) {
			continue;
		}

		const AIFloat3& ePos = enemy->GetPos();
		if ((maxPower <= threatMap->GetThreatAt(ePos)/* - enemy->GetThreat(role)*/)
			|| !terrainMgr->CanMoveToPos(area, ePos))
		{
			continue;
		}

		CCircuitDef* edef = enemy->GetCircuitDef();
		if ((edef == nullptr)  // TODO: for edef == nullptr check elevation and speed
			|| ((edef->GetCategory() & canTargetCat) == 0)
			|| ((edef->GetCategory() & noChaseCat) != 0)
			|| circuit->GetCircuitDef(edef->GetId())->IsIgnore())
		{
			continue;
		}
		const float elevation = map->GetElevationAt(ePos.x, ePos.z);
		const bool IsInWater = cdef->IsPredictInWater(elevation);
		if (edef->IsInWater(elevation, ePos.y)) {
			if (!(IsInWater ? cdef->HasSubToWater() : cdef->HasSurfToWater())) {  // notAW
				continue;
			}
		} else if (edef->IsAbleToFly()) {
			if (!(IsInWater ? cdef->HasSubToAir() : cdef->HasSurfToAir())) {  // notAA
				continue;
			}
		} else {
			if (!(IsInWater ? cdef->HasSubToLand() : cdef->HasSurfToLand())) {  // notAL
				continue;
			}
		}

		const float sqDist = pos.SqDistance2D(ePos);
		if (isLeashed && (ePos.SqDistance2D(basePos) > sqLeash) && (sqDist > SQUARE(900.f))) {  // [AA LEASH]
			continue;
		}
		if (wallUnit && (ePos.SqDistance2D(basePos) > sqWall)) {  // batch17k: hold the wall, no chases outside it
			continue;
		}
		if (minSqDist > sqDist) {
			minSqDist = sqDist;
			bestTarget = enemy;
		}
	}

	SetTarget(bestTarget);
	if (bestTarget != nullptr) {
		position = GetTarget()->GetPos();
	}
	// Return: target, startPos=leader->pos, endPos=position
}

void CAntiAirTask::FallbackDisengage()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const AIFloat3& startPos = leader->GetPos(circuit->GetLastFrame());

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathSingleQuery(
			leader, circuit->GetThreatMap(),
			startPos, position, pathfinder->GetSquareSize());
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyDisengagePath(static_cast<const CQueryPathSingle*>(query));
	});
}

void CAntiAirTask::ApplyDisengagePath(const CQueryPathSingle* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->path.empty()) {
		if (pPath->path.size() > 2) {
			ActivePath();
		}
		return;
	}

	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	for (CCircuitUnit* unit : units) {
		unit->GetTravelAct()->StateWait();
		TRY_UNIT(circuit, unit,
			unit->CmdMoveTo(position, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		)
	}
	state = State::ROAM;
}

void CAntiAirTask::ApplyTargetPath(const CQueryPathSingle* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->posPath.empty()) {
		ActivePath();
	} else {
		Fallback();
	}
}

void CAntiAirTask::FallbackSafePos()
{
	CCircuitAI* circuit = manager->GetCircuit();
	circuit->GetMilitaryManager()->FillSafePos(leader, urgentPositions);
	if (urgentPositions.empty()) {
		FallbackCommPos();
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
		this->ApplySafePos(static_cast<const CQueryPathMulti*>(query));
	});
}

void CAntiAirTask::ApplySafePos(const CQueryPathMulti* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->posPath.empty()) {
		position = pPath->posPath.back();
		ActivePath();
	} else {
		FallbackCommPos();
	}
}

void CAntiAirTask::FallbackCommPos()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	CCircuitUnit* commander = circuit->GetSetupManager()->GetCommander();
	if ((commander != nullptr) &&
		circuit->GetTerrainManager()->CanMoveToPos(leader->GetArea(), commander->GetPos(frame)))
	{
		// ApplyCommPos
		for (CCircuitUnit* unit : units) {
			unit->GetTravelAct()->StateWait();
			unit->Guard(commander, frame + FRAMES_PER_SEC * 60);
		}
		return;
	}

	Fallback();
}

void CAntiAirTask::Fallback()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	for (CCircuitUnit* unit : units) {
		unit->GetTravelAct()->StateWait();
		TRY_UNIT(circuit, unit,
			unit->CmdFightTo(position, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		)
	}
}

void CAntiAirTask::ApplyDamagedPath(const CQueryPathMulti* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->posPath.empty()) {
		position = pPath->posPath.back();
		ActivePath();
		state = State::DISENGAGE;
	} else {
		position = manager->GetCircuit()->GetSetupManager()->GetBasePos();
		Fallback();
	}
}

} // namespace circuit
