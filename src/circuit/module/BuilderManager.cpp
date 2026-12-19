/*
 * BuilderManager.cpp
 *
 *  Created on: Dec 1, 2014
 *      Author: rlcevg
 */

#include "module/BuilderManager.h"
#include <cstdio>  // [COMM WORK LOG] - REMOVE BEFORE UPSTREAM
#include <cstdlib>  // [COMM WORK TEST] - REMOVE BEFORE UPSTREAM
#include <cstdlib>  // [FIRST FACTORY TEST] - REMOVE BEFORE UPSTREAM
#include "module/EconomyManager.h"
#include "module/MilitaryManager.h"
#include "module/FactoryManager.h"
#include "map/InfluenceMap.h"
#include "map/ThreatMap.h"
#include "resource/MetalManager.h"
#include "scheduler/Scheduler.h"
#include "script/BuilderScript.h"
#include "setup/SetupManager.h"
#include "terrain/TerrainManager.h"
#include "terrain/path/PathFinder.h"
#include "terrain/path/QueryCostMap.h"
#include "task/NilTask.h"
#include "task/IdleTask.h"
#include "task/RetreatTask.h"
#include "task/builder/GenericTask.h"
#include "task/builder/WaitTask.h"
#include "task/builder/FactoryTask.h"
#include "task/builder/NanoTask.h"
#include "task/builder/StoreTask.h"
#include "task/builder/PylonTask.h"
#include "task/builder/EnergyTask.h"
#include "task/builder/GeoTask.h"
#include "task/builder/DefenceTask.h"
#include "task/builder/BunkerTask.h"
#include "task/builder/BigGunTask.h"
#include "task/builder/RadarTask.h"
#include "task/builder/SonarTask.h"
#include "task/builder/ConvertTask.h"
#include "task/builder/MexTask.h"
#include "task/builder/MexUpTask.h"
#include "task/builder/TerraformTask.h"
#include "task/builder/RepairTask.h"
#include "task/builder/ReclaimTask.h"
#include "task/builder/ResurrectTask.h"
#include "task/builder/PatrolTask.h"
#include "task/builder/GuardTask.h"
#include "task/builder/CombatTask.h"
#include "task/builder/BuildChain.h"
#include "CircuitAI.h"
#include <cstring>  // [PER-AI SWITCH]
#include <string>  // [PER-AI SWITCH]
#include "util/Utils.h"
#include "util/Profiler.h"
#include "json/json.h"

#include "spring/SpringCallback.h"

#include "Log.h"

namespace circuit {

// batch18c [BOP] build-order drill: why extractor jobs are not picked - REMOVE BEFORE UPSTREAM
enum BarbPickR { BPR_ASSIGN, BPR_NOSPARE, BPR_RADIUS, BPR_RANGE, BPR_UNREACH, BPR_UNSAFE, BPR_PATH, BPR_TRAVEL, BPR_OK, BPR_N };
static const char* barbPickRName[BPR_N] = {"assign", "noSpare", "radius", "range2000", "unreach", "unsafe", "path", "travel", "eligible"};
struct SBarbPick {
	long r[BPR_N] = {};
	std::map<std::string, int> picks;
	int calls = 0;
};
static std::map<int, SBarbPick> barbPick[3];  // 0 comm, 1 energizer, 2 general builder
static const char* BarbPickTypeName(const IBuilderTask* t)
{
	if (t == nullptr) {
		return "none";
	}
	switch (t->GetBuildType()) {
		case IBuilderTask::BuildType::FACTORY:   return "FACTORY";
		case IBuilderTask::BuildType::NANO:      return "NANO";
		case IBuilderTask::BuildType::STORE:     return "STORE";
		case IBuilderTask::BuildType::ENERGY:    return "ENERGY";
		case IBuilderTask::BuildType::GEO:       return "GEO";
		case IBuilderTask::BuildType::DEFENCE:   return "DEFENCE";
		case IBuilderTask::BuildType::RADAR:     return "RADAR";
		case IBuilderTask::BuildType::CONVERT:   return "CONVERT";
		case IBuilderTask::BuildType::MEX:       return "MEX";
		case IBuilderTask::BuildType::MEXUP:     return "MEXUP";
		case IBuilderTask::BuildType::REPAIR:    return "REPAIR";
		case IBuilderTask::BuildType::RECLAIM:   return "RECLAIM";
		case IBuilderTask::BuildType::RESURRECT: return "RESURRECT";
		case IBuilderTask::BuildType::PATROL:    return "PATROL";
		case IBuilderTask::BuildType::GUARD:     return "GUARD";
		case IBuilderTask::BuildType::COMBAT:    return "COMBAT";
		case IBuilderTask::BuildType::WAIT:      return "WAIT";
		default: return "OTHER";
	}
}
static void BarbPickProbe(CCircuitAI* circuit, CBuilderManager* mgr, CCircuitUnit* unit, const IBuilderTask* picked,
		int picker, const CQueryCostMap* query, float sqMaxBaseRange)
{
	SBarbPick& st = barbPick[picker][circuit->GetSkirmishAIId()];
	++st.calls;
	++st.picks[BarbPickTypeName(picked)];
	if ((picked != nullptr) && (picked->GetBuildType() == IBuilderTask::BuildType::MEX)) {
		return;
	}
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	CCircuitDef* cdef = unit->GetCircuitDef();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CMetalManager* metalMgr = circuit->GetMetalManager();
	CPathFinder* pathfinder = circuit->GetPathfinder();
	const CMetalData::Clusters& clusters = metalMgr->GetClusters();
	const float maxSpeed = cdef->GetSpeed() / pathfinder->GetSquareSize() * COST_BASE;
	const int buildDistance = std::max<int>(cdef->GetBuildDistance(), pathfinder->GetSquareSize());
	const bool commNotReady = !circuit->GetEconomyManager()->IsExcessed();
	for (const IBuilderTask* t : mgr->GetTasks(IBuilderTask::BuildType::MEX)) {
		const AIFloat3& bp = t->GetPosition();
		const AIFloat3 buildPos = geom::is_valid(bp) ? bp : pos;
		const int ci = metalMgr->FindNearestCluster(buildPos);
		const AIFloat3& testPos = (ci < 0) ? buildPos : clusters[ci].position;
		BarbPickR r = BPR_OK;
		const bool isClose = pos.SqDistance2D(buildPos) < SQUARE(buildDistance);
		if (!t->CanAssignTo(unit)) {
			r = BPR_ASSIGN;
		} else if ((picker == 0) && commNotReady && (t->GetBuildDef() != nullptr) && (t->GetPriority() != IBuilderTask::Priority::NOW)) {
			r = BPR_NOSPARE;
		} else if ((picker == 0) && ((basePos.SqDistance2D(testPos) > sqMaxBaseRange) || (basePos.SqDistance2D(buildPos) > sqMaxBaseRange))) {
			r = BPR_RADIUS;
		} else if ((picker == 1) && ((pos.SqDistance2D(testPos) > SQUARE(2000.f))
				|| (basePos.SqDistance2D(testPos) > std::max(pos.SqDistance2D(basePos), SQUARE(2000.f)))))
		{
			r = BPR_RANGE;
		} else if (!terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())) {
			r = BPR_UNREACH;
		} else if (circuit->GetInflMap()->GetInfluenceAt((picker == 2) ? buildPos : testPos) < -INFL_EPS) {
			r = BPR_UNSAFE;
		} else if (!isClose && (query != nullptr) && (query->GetCostAt(buildPos, buildDistance) < 0.f)) {
			r = BPR_PATH;
		} else if ((picker != 2) && !isClose && (query != nullptr)
				&& (std::max(query->GetCostAt(buildPos, buildDistance), COST_BASE) >= MAX_TRAVEL_SEC * maxSpeed))
		{
			r = BPR_TRAVEL;
		}
		++st.r[r];
	}
}
std::string BarbBoPickStats(int ai)  // batch18c: called by CircuitAI every 30 s
{
	static const char* pn[3] = {"comm", "ener", "bld"};
	std::string out;
	for (int p = 0; p < 3; ++p) {
		SBarbPick& st = barbPick[p][ai];
		if (st.calls == 0) {
			continue;
		}
		out += std::string(" | ") + pn[p] + " calls=" + std::to_string(st.calls) + " picks:";
		for (auto& kv : st.picks) {
			out += " " + kv.first + "=" + std::to_string(kv.second);
		}
		out += " mexJobs:";
		for (int i = 0; i < BPR_N; ++i) {
			if (st.r[i] > 0) {
				out += std::string(" ") + barbPickRName[i] + "=" + std::to_string(st.r[i]);
			}
		}
		st = SBarbPick();
	}
	return out;
}

// [PER-AI SWITCH] test-only: BARB_NO_X=1 -> off for all AIs; BARB_NO_X=ai1 or ai0,ai2 -> off for those AIs - REMOVE BEFORE UPSTREAM
static bool BarbOff(const CCircuitAI* c, const char* name)
{
	const char* v = getenv(name);
	if (v == nullptr) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	const std::string list = std::string(",") + v + ",";
	return list.find(",ai" + std::to_string(c->GetSkirmishAIId()) + ",") != std::string::npos;
}

using namespace springai;

bool BarbCommAvoid(CCircuitAI* c, const AIFloat3& p);  // batch17o6 [COMM AVOID] CombatTask.cpp

CBuilderManager::CBuilderManager(CCircuitAI* circuit)
		: ITaskModule(circuit, new CBuilderScript(circuit->GetScriptManager(), this))
		, assistCount(0)
		, guardCount(0)
		, buildTasksCount(0)
		, buildPower(.0f)
		, dangerHysteresis(MAX_TRAVEL_SEC * FRAMES_PER_SEC)
{
	circuit->GetScheduler()->RunOnInit(CScheduler::GameJob(&CBuilderManager::Init, this));

	buildTasks.resize(static_cast<IBuilderTask::BT>(IBuilderTask::BuildType::_SIZE_));

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	for (auto mtId : workerMobileTypes) {
		for (auto& area : terrainMgr->GetMobileTypeById(mtId)->area) {
			buildAreas[&area] = std::map<CCircuitDef*, int>();
		}
	}
	buildAreas[nullptr] = std::map<CCircuitDef*, int>();  // air
}

CBuilderManager::~CBuilderManager()
{
	for (auto& kv1 : buildChains) {
		for (auto& kv2 : kv1.second) {
			delete kv2.second;
		}
	}
}

void CBuilderManager::InitHandlers()
{
	/*
	 * worker handlers
	 */
	auto workerCreatedHandler = [this](CCircuitUnit* unit, CCircuitUnit* builder) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			nilTask->AssignTo(unit);
			this->circuit->AddActionUnit(unit);
		}
		CEconomyManager* economyMgr = this->circuit->GetEconomyManager();
		if (unit->GetUnit()->IsBeingBuilt() && !economyMgr->IsEnergyStalling() && !economyMgr->IsMetalEmpty()) {
			Enqueue(TaskB::Repair(IBuilderTask::Priority::NORMAL, unit));
		}
	};
	auto workerFinishedHandler = [this](CCircuitUnit* unit) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			this->circuit->AddActionUnit(unit);
		}
		nilTask->RemoveAssignee(unit);
		idleTask->AssignTo(unit);

		++buildAreas[unit->GetArea()][unit->GetCircuitDef()];

		AddBuildPower(unit);
		CMilitaryManager* militaryMgr = this->circuit->GetMilitaryManager();
		militaryMgr->AddResponse(unit);
		workers.insert(unit);
		if (unit->GetCircuitDef()->IsAbleToAssist()) {
			++assistCount;
		}

		AddBuildList(unit, 0);

		UnitAdded(unit, UseAs::BUILDER);

		if (!unit->GetCircuitDef()->IsAttacker()
			&& !unit->GetCircuitDef()->IsAbleToFly()
			&& (militaryMgr->GetTasks(IFighterTask::FightType::GUARD).size() < militaryMgr->GetGuardTaskNum()))
		{
			militaryMgr->Enqueue(TaskF::Guard(unit));
		}
	};
	auto workerIdleHandler = [this](CCircuitUnit* unit) {
		// FIXME: Avoid instant task reassignment, its only valid on build order fail.
		//        Can cause idle builder, but Watchdog should catch it eventually.
		//        Unfortunately can't use EVENT_COMMAND_FINISHED because there is no unique commandId like unitId
		if (this->circuit->GetLastFrame() > unit->GetTaskFrame()/* + FRAMES_PER_SEC*/) {
			unit->GetTask()->OnUnitIdle(unit);
		}
	};
	auto workerDamagedHandler = [](CCircuitUnit* unit, CEnemyInfo* attacker) {
		unit->GetTask()->OnUnitDamaged(unit, attacker);
	};
	auto workerDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		IUnitTask* task = unit->GetTask();
		task->OnUnitDestroyed(unit, attacker);  // can change task
		unit->GetTask()->RemoveAssignee(unit);  // Remove unit from IdleTask

		if (task->GetType() == IUnitTask::Type::NIL) {
			return;
		}
		--buildAreas[unit->GetArea()][unit->GetCircuitDef()];

		DelBuildPower(unit);
		CMilitaryManager* militaryMgr = this->circuit->GetMilitaryManager();
		militaryMgr->DelResponse(unit);

		workers.erase(unit);
		costQueries.erase(unit);
		dangerTime.erase(unit);
		if (unit->GetCircuitDef()->IsAbleToAssist()) {
			--assistCount;
		}

		RemoveBuildList(unit, 0);

		UnitRemoved(unit, UseAs::BUILDER);
	};

	/*
	 * resurrect-bots
	 */
	auto rezzFinishedHandler = [this](CCircuitUnit* unit) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			this->circuit->AddActionUnit(unit);
		}
		nilTask->RemoveAssignee(unit);
		idleTask->AssignTo(unit);

		CMilitaryManager* militaryMgr = this->circuit->GetMilitaryManager();
		militaryMgr->AddResponse(unit);

		workers.insert(unit);

		UnitAdded(unit, UseAs::REZZER);
	};
	auto rezzDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		IUnitTask* task = unit->GetTask();
		task->OnUnitDestroyed(unit, attacker);  // can change task
		unit->GetTask()->RemoveAssignee(unit);  // Remove unit from IdleTask

		if (task->GetType() == IUnitTask::Type::NIL) {
			return;
		}
		CMilitaryManager* militaryMgr = this->circuit->GetMilitaryManager();
		militaryMgr->DelResponse(unit);

		workers.erase(unit);
		costQueries.erase(unit);
		dangerTime.erase(unit);

		UnitRemoved(unit, UseAs::REZZER);
	};

	/*
	 * building handlers
	 */
	auto buildingDamagedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		if (!unit->IsAttrNoRepair()) {
			Enqueue(TaskB::Repair(IBuilderTask::Priority::HIGH, unit));
		}
	};
	auto buildingDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		int frame = this->circuit->GetLastFrame();
		int facing = unit->GetUnit()->GetBuildingFacing();
		this->circuit->GetTerrainManager()->DelBlocker(unit->GetCircuitDef(), unit->GetPos(frame), facing, true);
	};

	/*
	 * mex handlers;
	 */
	auto mexDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		const AIFloat3& pos = unit->GetPos(this->circuit->GetLastFrame());
		CCircuitDef* mexDef = unit->GetCircuitDef();
		const int facing = unit->GetUnit()->GetBuildingFacing();
		this->circuit->GetTerrainManager()->DelBlocker(mexDef, pos, facing, true);
		int index = this->circuit->GetMetalManager()->FindNearestSpot(pos);
		if ((index < 0) || (reclaimUnits.find(unit) != reclaimUnits.end())) {
			return;
		}

		// check stacked mexes
		const auto& unitIds = this->circuit->GetCallback()->GetFriendlyUnitIdsIn(pos, SQUARE_SIZE, false);
		for (ICoreUnit::Id unitId : unitIds) {
			CCircuitUnit* mex = this->circuit->GetTeamUnit(unitId);
			// FIXME: How to check !unit->IsDead? health can be 0.999 for unit being built and dissipated when this event hits
			if ((mex != nullptr) && mex->GetCircuitDef()->IsMex()
				&& (mex->GetUnit()->GetHealth() > 0.f) && !mex->GetUnit()->IsBeingBuilt())
			{
				return;
			}
		}
		this->circuit->GetMetalManager()->SetOpenSpot(index, true);
		this->circuit->GetEconomyManager()->SetOpenMexSpot(index, true);
	};

	/*
	 * heavy handlers
	 */
//	auto heavyCreatedHandler = [this](CCircuitUnit* unit, CCircuitUnit* builder) {
//		CEconomyManager* economyMgr = this->circuit->GetEconomyManager();
//		if (economyMgr->GetAvgMetalIncome() * economyMgr->GetEcoFactor() > 32.0f) {
//			TRY_UNIT(this->circuit, unit,
//				unit->CmdPriority(2);
//			)
////			EnqueueRepair(IBuilderTask::Priority::LOW, unit);
//		}
//	};

	const Json::Value& root = circuit->GetSetupManager()->GetConfig();
	const Json::Value& retreat = root["retreat"]["builder"];
	const float minRet = retreat.get((unsigned)0, 0.8f).asFloat();
	const float maxRet = retreat.get((unsigned)1, 0.8f).asFloat();
	const float builderRet = (float)rand() / RAND_MAX * (maxRet - minRet) + minRet;
	const float retMod = retreat.get((unsigned)2, 1.0f).asFloat();
	const float goalBuildMod = root["economy"].get("build_mod", 320.f).asFloat();

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	for (CCircuitDef& cdef : circuit->GetCircuitDefs()) {
		CCircuitDef::Id unitDefId = cdef.GetId();
		if (cdef.IsMobile()) {
			if (cdef.GetDef()->IsBuilder()) {
				if (cdef.IsBuilder()) {
					createdHandler[unitDefId]   = workerCreatedHandler;
					finishedHandler[unitDefId]  = workerFinishedHandler;
					idleHandler[unitDefId]      = workerIdleHandler;
					damagedHandler[unitDefId]   = workerDamagedHandler;
					destroyedHandler[unitDefId] = workerDestroyedHandler;

					int mtId = terrainMgr->GetMobileTypeId(unitDefId);
					if (mtId >= 0) {  // not air
						workerMobileTypes.insert(mtId);
					}
					workerDefs[&cdef] = SWorkExt{false, false};
				} else if (cdef.IsAbleToResurrect()) {
					createdHandler[unitDefId]   = workerCreatedHandler;
					finishedHandler[unitDefId]  = rezzFinishedHandler;
					idleHandler[unitDefId]      = workerIdleHandler;
					damagedHandler[unitDefId]   = workerDamagedHandler;
					destroyedHandler[unitDefId] = rezzDestroyedHandler;
				}

				cdef.SetRetreat((cdef.GetRetreat() < 0.f) ? builderRet : cdef.GetRetreat() * retMod);
//			} else if (cdef->GetCostM() >= 1000.f) {
//				createdHandler[unitDefId] = heavyCreatedHandler;
			}
		} else {
			damagedHandler[unitDefId] = buildingDamagedHandler;
			if (cdef.IsMex()) {
				destroyedHandler[unitDefId] = mexDestroyedHandler;
			} else {
				destroyedHandler[unitDefId] = buildingDestroyedHandler;
			}
		}

		if (cdef.GetGoalBuildMod() < 0.f) {
			cdef.SetGoalBuildMod(goalBuildMod);
		}
	}

	ReadConfig();
}

void CBuilderManager::ReadConfig()
{
	const Json::Value& root = circuit->GetSetupManager()->GetConfig();
	const std::string& cfgName = circuit->GetSetupManager()->GetConfigName();

	const Json::Value& econ = root["economy"];
	terraDef = circuit->GetCircuitDef(econ.get("terra", "").asCString());
	if (terraDef == nullptr) {
		terraDef = circuit->GetEconomyManager()->GetSideInfo().defaultDef;
	}
	goalExecTime = econ.get("goal_exec", 16.f).asFloat();

	const Json::Value& cond = root["porcupine"]["superweapon"]["condition"];
	super.minIncome = cond.get((unsigned)0, 50.f).asFloat();
	super.maxTime = cond.get((unsigned)1, 300.f).asFloat();

	SBuildInfo::DirName& dirNames = SBuildInfo::GetDirNames();
	SBuildInfo::CondName& condNames = SBuildInfo::GetCondNames();
	SBuildInfo::PrioName& prioNames = SBuildInfo::GetPrioNames();
	IBuilderTask::BuildName& buildNames = IBuilderTask::GetBuildNames();
	const Json::Value& build = root["build_chain"];
	for (const std::string& catName : build.getMemberNames()) {
		auto it = buildNames.find(catName);
		if (it == buildNames.end()) {
			circuit->LOG("CONFIG %s: has unknown category '%s'", cfgName.c_str(), catName.c_str());
			continue;
		}

		std::unordered_map<CCircuitDef*, SBuildChain*>& defMap = buildChains[static_cast<IBuilderTask::BT>(it->second)];
		const Json::Value& catChain = build[catName];
		for (const std::string& defName : catChain.getMemberNames()) {
			CCircuitDef* cdef = circuit->GetCircuitDef(defName.c_str());
			if (cdef == nullptr) {
				circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), defName.c_str());
				continue;
			}

			SBuildChain bc;
			const Json::Value& buildQueue = catChain[defName];
			bc.isPylon = buildQueue.get("pylon", false).asBool();
			bc.isPorc = buildQueue.get("porc", false).asBool();
			bc.isTerra = buildQueue.get("terra", false).asBool();

			const Json::Value& engy = buildQueue["energy"];
			bc.energy = engy.get(unsigned(0), -1.f).asFloat();
			bc.isMexEngy = engy[1].isString();

			const Json::Value& hub = buildQueue["hub"];
			bc.hub.reserve(hub.size());
			for (const Json::Value& que : hub) {
				std::vector<SBuildInfo> queue;
				queue.reserve(que.size());
				for (const Json::Value& part : que) {
					SBuildInfo bi;

					const std::string& partName = part.get("unit", "").asString();
					bi.cdef = circuit->GetCircuitDef(partName.c_str());
					if (bi.cdef == nullptr) {
						circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), partName.c_str());
						continue;
					}

					const std::string& cat = part.get("category", "").asString();
					auto it = buildNames.find(cat);
					if (it == buildNames.end()) {
						circuit->LOG("CONFIG %s: has unknown category '%s'", cfgName.c_str(), cat.c_str());
						continue;
					}
					bi.buildType = it->second;

					UnitDef* unitDef = cdef->GetDef();
					bi.offset = ZeroVector;
					bi.direction = SBuildInfo::Direction::NONE;
					const Json::Value& off = part["offset"];
					if (off.isArray()) {
						bi.offset = AIFloat3(off.get((unsigned)0, 0.f).asFloat(), 0.f, off.get((unsigned)1, 0.f).asFloat());
						if (bi.offset.x < -1e-3f) {
							bi.offset.x -= unitDef->GetXSize() * SQUARE_SIZE / 2;
						} else if (bi.offset.x > 1e-3f) {
							bi.offset.x += unitDef->GetXSize() * SQUARE_SIZE / 2;
						}
						if (bi.offset.z < -1e-3f) {
							bi.offset.z -= unitDef->GetZSize() * SQUARE_SIZE / 2;
						} else if (bi.offset.z > 1e-3f) {
							bi.offset.z += unitDef->GetZSize() * SQUARE_SIZE / 2;
						}
					} else if (off.isObject() && !off.empty()) {
						float delta = 0.f;
						std::string dir = off.getMemberNames().front();
						auto it = dirNames.find(dir);
						if (it != dirNames.end()) {
							bi.direction = it->second;
							delta = off[dir].asFloat();
						}
						switch (bi.direction) {
							case DIRECTION(LEFT): {
								bi.offset.x = delta + unitDef->GetXSize() * SQUARE_SIZE / 2;
							} break;
							case DIRECTION(RIGHT): {
								bi.offset.x = -(delta + unitDef->GetXSize() * SQUARE_SIZE / 2);
							} break;
							case DIRECTION(FRONT): {
								bi.offset.z = delta + unitDef->GetZSize() * SQUARE_SIZE / 2;
							} break;
							case DIRECTION(BACK): {
								bi.offset.z = -(delta + unitDef->GetZSize() * SQUARE_SIZE / 2);
							} break;
							default: break;
						}
					}

					bi.condition = SBuildInfo::Condition::ALWAYS;
					const Json::Value& condition = part["condition"];
					if (!condition.isNull()) {
						std::string cond = condition.getMemberNames().front();
						auto it = condNames.find(cond);
						if (it != condNames.end()) {
							bi.condition = it->second;
							const Json::Value& value = condition[cond];
							if (value.isBool()) {
								bi.value = value.asBool() ? 1.f : -1.f;
							} else {
								bi.value = condition.get(cond, 1.f).asFloat();
							}
						}
					}

					{
						const std::string& prio = part.get("priority", "").asString();
						auto it = prioNames.find(prio);
						bi.priority = (it != prioNames.end()) ? it->second : IBuilderTask::Priority::NORMAL;
					}

					queue.push_back(bi);
				}
				bc.hub.push_back(queue);
			}

			defMap[cdef] = new SBuildChain(bc);
		}
	}
}

void CBuilderManager::Init()
{
	CSetupManager::StartFunc subinit = [this](const AIFloat3& pos) {
		CScheduler* scheduler = circuit->GetScheduler().get();
		const int interval = 8;
		const int offset = circuit->GetSkirmishAIId() % interval;
		scheduler->RunJobEvery(CScheduler::GameJob(&CBuilderManager::UpdateIdle, this), interval, offset + 0);
		scheduler->RunJobEvery(CScheduler::GameJob(&CBuilderManager::Update, this), 1/*interval*/, offset + 1);

		scheduler->RunJobEvery(CScheduler::GameJob(&CBuilderManager::Watchdog, this),
								FRAMES_PER_SEC * 60,
								circuit->GetSkirmishAIId() * WATCHDOG_COUNT + 10);
	};

	circuit->GetSetupManager()->ExecOnFindStart(subinit);
}

int CBuilderManager::UnitCreated(CCircuitUnit* unit, CCircuitUnit* builder)
{
	auto search = createdHandler.find(unit->GetCircuitDef()->GetId());
	if (search != createdHandler.end()) {
		search->second(unit, builder);
	}

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	if (builder == nullptr) {
		if (!unit->GetCircuitDef()->IsMobile() && !terrainMgr->ResignAllyBuilding(unit)) {
			// enemy unit captured
			const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
			terrainMgr->AddBlocker(unit->GetCircuitDef(), pos, unit->GetUnit()->GetBuildingFacing(), true);
		}
		return 0; //signaling: OK
	}

	IUnitTask* task = builder->GetTask();
	if (task == nullptr) {
		return 0; //signaling: OK
	} else if (task->GetType() != IUnitTask::Type::BUILDER) {
		if ((task->GetType() == IUnitTask::Type::PLAYER) && !unit->GetCircuitDef()->IsMobile()) {
			// payer resurrected building
			const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
			terrainMgr->AddBlocker(unit->GetCircuitDef(), pos, unit->GetUnit()->GetBuildingFacing(), true);
		}
		return 0; //signaling: OK
	}

	IBuilderTask* taskB = static_cast<IBuilderTask*>(task);
	if (unit->GetUnit()->IsBeingBuilt()) {
		// NOTE: Try to cope with wrong event order, when different units created within same task.
		//       Real example: unit starts building, but hlt kills structure right away. UnitDestroyed invoked and new task assigned to unit.
		//       But for some engine-bugged reason unit is not idle and retries same building. UnitCreated invoked for new task with wrong target.
		//       Next workaround unfortunately doesn't mark bugged building on blocking map.
		if ((taskB->GetTarget() == nullptr) && (taskB->GetBuildDef() != nullptr) &&
			(*taskB->GetBuildDef() == *unit->GetCircuitDef()) && taskB->IsEqualBuildPos(unit))
		{
#if 0
			AIFloat3 bp = taskB->GetBuildPos();
			circuit->GetDrawer()->AddPoint(bp, "bp");
			AIFloat3 up = unit->GetPos(circuit->GetLastFrame());
			circuit->GetDrawer()->AddPoint(up, "up");
			circuit->LOG("%s | bp = %f, %f | up = %f, %f", unit->GetCircuitDef()->GetDef()->GetName(), bp.x, bp.z, up.x, up.z);
#endif
			taskB->UpdateTarget(unit);
			MarkUnfinishedUnit(unit, taskB);
		} else {
			// reclaim lost unit
			AssignTask(builder, Enqueue(TaskB::Reclaim(IBuilderTask::Priority::HIGH, unit)));
		}
	} else {
		if ((taskB->GetBuildType() == IBuilderTask::BuildType::RESURRECT) && !unit->GetCircuitDef()->IsMobile()) {
			// FIXME: Ideally this would go into CBResurrectTask::Finish,
			//        but it has no idea about unit being resurrected.
			const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
			terrainMgr->AddBlocker(unit->GetCircuitDef(), pos, unit->GetUnit()->GetBuildingFacing(), true);
		}
		DoneTask(taskB);
	}

	return 0; //signaling: OK
}

int CBuilderManager::UnitFinished(CCircuitUnit* unit)
{
	auto iter = unfinishedUnits.find(unit);
	if (iter != unfinishedUnits.end()) {
		DoneTask(iter->second);
	}
	auto itre = repairUnits.find(unit->GetId());
	if (itre != repairUnits.end()) {
		DoneTask(itre->second);
	}
	auto itcl = reclaimUnits.find(unit);
	if ((itcl != reclaimUnits.end()) && (itcl->second != nullptr)) {
		AbortTask(itcl->second);
	}

	auto search = finishedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != finishedHandler.end()) {
		search->second(unit);
	}

	return 0; //signaling: OK
}

int CBuilderManager::UnitIdle(CCircuitUnit* unit)
{
	auto search = idleHandler.find(unit->GetCircuitDef()->GetId());
	if (search != idleHandler.end()) {
		search->second(unit);
	}

	return 0; //signaling: OK
}

int CBuilderManager::UnitDamaged(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	auto search = damagedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != damagedHandler.end()) {
		search->second(unit, attacker);
	}

	return 0; //signaling: OK
}

int CBuilderManager::UnitDestroyed(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	auto iter = unfinishedUnits.find(unit);
	if (iter != unfinishedUnits.end()) {
		AbortTask(iter->second);
	}
	auto itre = repairUnits.find(unit->GetId());
	if (itre != repairUnits.end()) {
		AbortTask(itre->second);
	}
	auto itcl = reclaimUnits.find(unit);
	if ((itcl != reclaimUnits.end()) && (itcl->second != nullptr)) {
		DoneTask(itcl->second);
	}

	auto search = destroyedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != destroyedHandler.end()) {
		search->second(unit, attacker);
	}

	return 0; //signaling: OK
}

void CBuilderManager::AddBuildPower(CCircuitUnit* unit)
{
	buildPower += unit->GetBuildSpeed();
}

void CBuilderManager::DelBuildPower(CCircuitUnit* unit)
{
	buildPower -= unit->GetBuildSpeed();
}

const std::set<IBuilderTask*>& CBuilderManager::GetTasks(IBuilderTask::BuildType type) const
{
	assert(type < IBuilderTask::BuildType::_SIZE_);
	return buildTasks[static_cast<IBuilderTask::BT>(type)];
}

void CBuilderManager::ActivateTask(IBuilderTask* task)
{
	if ((task->GetType() == IUnitTask::Type::BUILDER) && (task->GetBuildType() < IBuilderTask::BuildType::_SIZE_)) {
		buildTasks[static_cast<IBuilderTask::BT>(task->GetBuildType())].insert(task);
		buildTasksCount++;
	}
	updateTasks.push_back(task);
	task->Activate();
}

// batch18o3 [SAFE LAB] a factory goes into the safe zone behind the start (away from the map centre)
// batch18q [MEX FLOW] extractor jobs made / finished / dropped and why - test-only - REMOVE BEFORE UPSTREAM
struct SBarbMexFlow {
	int made = 0, done = 0, dropped = 0, droppedStarted = 0;
	std::map<std::string, int> why;
	int nextLog = 0;
};
static std::map<int, SBarbMexFlow> barbMexFlow;
static void BarbMexFlowLog(CCircuitAI* c)
{
	SBarbMexFlow& m = barbMexFlow[c->GetSkirmishAIId()];
	const int f = c->GetLastFrame();
	if (f < m.nextLog) {
		return;
	}
	m.nextLog = (f / (FRAMES_PER_SEC * 60) + 1) * FRAMES_PER_SEC * 60;
	std::string w;
	for (const auto& kv : m.why) {
		w += " " + kv.first + "=" + std::to_string(kv.second);
	}
	c->LOG("[MEX FLOW] ai=%d t=%d:%02d made=%d done=%d dropped=%d (started %d)%s",
			c->GetSkirmishAIId(), f / 1800, (f / 30) % 60, m.made, m.done, m.dropped, m.droppedStarted, w.c_str());
	const int next = m.nextLog;
	m = SBarbMexFlow();
	m.nextLog = next;
}

// batch18s [SAFE LAB] sites chosen (with the frame) and sites that could not be built
struct SBarbLabSites {
	std::vector<std::pair<AIFloat3, int>> chosen;
	std::vector<AIFloat3> bad;
};
static std::map<int, SBarbLabSites> barbLabSites;

static size_t GetTasksBarb(CCircuitAI* circuit)


{
	return circuit->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY).size();
}

AIFloat3 BarbSafeLabPos(CCircuitAI* circuit, CCircuitDef* facDef, CCircuitDef* reprDef, const AIFloat3& pos)
{
	if ((facDef == nullptr) || !geom::is_valid(pos) || BarbOff(circuit, "BARB_NO_SAFE_LAB")) {
		return pos;
	}
	auto envF = [](const char* k, float d) { const char* v = getenv(k); return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : d; };
	const AIFloat3 start = circuit->GetSetupManager()->GetStartPos();
	if (pos.distance2D(start) > envF("BARB_SAFE_LAB_MAXR", 1500.f)) {
		return pos;  // a far plant (sea plant, forward base): leave it
	}
	const AIFloat3 centre = CTerrainManager::GetTerrainCenter();
	float bx = start.x - centre.x;
	float bz = start.z - centre.z;
	const float bl = sqrtf(bx * bx + bz * bz);
	if (bl < 500.f) {
		return pos;  // start at the centre: no "behind"
	}
	bx /= bl;
	bz /= bl;
	const int k = circuit->GetFactoryManager()->GetFactoryCount() + (int)GetTasksBarb(circuit);
	SBarbLabSites& labSites = barbLabSites[circuit->GetSkirmishAIId()];  // batch18s
	if ((int)labSites.bad.size() >= (int)envF("BARB_SAFE_LAB_FAILS", 2.f)) {
		return pos;  // its safe zone cannot take a lab: normal placement
	}

	static const float ang[] = {0.f, 45.f, -45.f, 90.f, -90.f, 22.f, -22.f, 67.f, -67.f};
	const float dist = envF("BARB_SAFE_LAB_D", 420.f);
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CCircuitDef* moveDef = ((reprDef != nullptr) && (reprDef->GetMobileId() >= 0)) ? reprDef : facDef;
	for (int t = 0; t < 9; ++t) {
		const float a = ang[(k + t) % 9] * 3.14159265f / 180.f;
		const float dx = bx * cosf(a) - bz * sinf(a);
		const float dz = bx * sinf(a) + bz * cosf(a);
		AIFloat3 p(start.x + dx * dist, start.y, start.z + dz * dist);
		CTerrainManager::CorrectPosition(p);
		const AIFloat3 bp = terrainMgr->GetBuildPosition(moveDef, p);
		bool barbBad = false;  // batch18s skip sites that failed before
		for (const AIFloat3& b : labSites.bad) {
			if (geom::is_valid(bp) && (b.SqDistance2D(bp) < SQUARE(250.f))) {
				barbBad = true;
			}
		}
		if (barbBad) {
			continue;
		}
		if (geom::is_valid(bp) && (bp.distance2D(start) < dist + 350.f) && terrainMgr->CanBeBuiltAtSafe(facDef, bp)) {
			labSites.chosen.push_back(std::make_pair(bp, circuit->GetLastFrame()));  // batch18s
			if (labSites.chosen.size() > 16) {
				labSites.chosen.erase(labSites.chosen.begin());
			}

			const int f = circuit->GetLastFrame();
			circuit->LOG("[SAFE LAB] ai=%d t=%d:%02d %s moved from %.0f,%.0f (%.0f from start) to %.0f,%.0f (%.0f from start, slot %d)",
					circuit->GetSkirmishAIId(), f / 1800, (f / 30) % 60, facDef->GetDef()->GetName(), pos.x, pos.z, pos.distance2D(start),
					bp.x, bp.z, bp.distance2D(start), (k + t) % 9);  // test-only - REMOVE BEFORE UPSTREAM
			return bp;
		}
	}
	return pos;
}

IBuilderTask* CBuilderManager::Enqueue(const TaskB::SBuildTask& ti)
{
	IBuilderTask* task;

	switch (ti.type) {
		case IBuilderTask::BuildType::FACTORY: {
			const SResource cost = ti.b.isPlop ? SResource{1.f, 0.f} : SResource{ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			const AIFloat3 barbPos = ti.b.isPlop ? ti.position : BarbSafeLabPos(circuit, ti.buildDef, ti.ref.reprDef, ti.position);  // batch18o3
			task = new CBFactoryTask(this, ti.priority, ti.buildDef, ti.ref.reprDef, barbPos, cost, ti.f.shake, ti.b.isPlop, ti.timeout);

			if (ti.isActive) {
				task->Activate();  // circuit->GetFactoryManager()->ApplySwitchFrame();
			}
		} break;
		case IBuilderTask::BuildType::NANO: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBNanoTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::STORE: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBStoreTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::PYLON: {
			task = new CBPylonTask(this, ti.priority, ti.buildDef, ti.position, ti.ref.link, ti.cost, ti.timeout);
		} break;
		case IBuilderTask::BuildType::ENERGY: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBEnergyTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::GEO: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBGeoTask(this, ti.priority, ti.buildDef, ti.i.spotId, ti.position, cost, ti.timeout);
		} break;
//		case IBuilderTask::BuildType::GEOUP: {
//		} break;
		case IBuilderTask::BuildType::DEFENCE: {  // lotus, defender, stardust, stinger
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBDefenceTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::BUNKER: {  // ddm, anni
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBBunkerTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::BIG_GUN: {  // super weapons
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBBigGunTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::RADAR: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBRadarTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::SONAR: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBSonarTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::CONVERT: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBConvertTask(this, ti.priority, ti.buildDef, ti.position, cost, ti.f.shake, ti.timeout);
		} break;
		case IBuilderTask::BuildType::MEX: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBMexTask(this, ti.priority, ti.buildDef, ti.i.spotId, ti.position, cost, ti.timeout);
			++barbMexFlow[circuit->GetSkirmishAIId()].made;  // batch18q
			BarbMexFlowLog(circuit);
		} break;

		case IBuilderTask::BuildType::MEXUP: {
			const SResource cost = {ti.buildDef->GetCostM(), ti.buildDef->GetCostE()};
			task = new CBMexUpTask(this, ti.priority, ti.buildDef, ti.i.spotId, ti.position, cost, ti.timeout);
		} break;
		case IBuilderTask::BuildType::REPAIR: {
			auto it = repairUnits.find(ti.ref.target->GetId());
			if ((it != repairUnits.end()) && (it->second != nullptr)) {
				return it->second;
			}
			task = new CBRepairTask(this, ti.priority, ti.ref.target, ti.timeout);
		} break;
		case IBuilderTask::BuildType::RECLAIM: {
			if (ti.ref.target != nullptr) {
				auto it = reclaimUnits.find(ti.ref.target);
				if ((it != reclaimUnits.end()) && (it->second != nullptr)) {  // TODO: Rework RegisterReclaim() that puts nullptr into reclaimUnits
					return it->second;
				}
				task = new CBReclaimTask(this, ti.priority, ti.ref.target, ti.timeout);
			} else {
				task = new CBReclaimTask(this, ti.priority, ti.position, ti.cost, ti.timeout, ti.f.radius, ti.b.isMetal);
			}
		} break;
		case IBuilderTask::BuildType::RESURRECT: {
			task = new CBResurrectTask(this, ti.priority, ti.position, ti.cost, ti.timeout, ti.f.radius);
		} break;
//		case IBuilderTask::BuildType::RECRUIT: {
//		} break;
		case IBuilderTask::BuildType::TERRAFORM: {
			if (ti.ref.target != nullptr) {
				task = new CBTerraformTask(this, ti.priority, ti.ref.target, ti.cost, ti.timeout);
			} else {
				task = new CBTerraformTask(this, ti.priority, ti.position, ti.cost, ti.timeout);
			}
		} break;
		default: {
			// FIXME: CBGenericTask is a workaround and should be fixed to remain as crash handler.
			//        Currently used by build_chain->hub config.
			//        There's no way for AS to distinguish generic from real BuildType task. Save/Load gets confused.
			task = new CBGenericTask(this, ti.type, ti.priority, ti.buildDef, ti.position, ti.cost, ti.f.shake, ti.timeout);
		} break;
	}

	if (ti.isActive) {
		buildTasks[static_cast<IBuilderTask::BT>(ti.type)].insert(task);
		buildTasksCount++;
		updateTasks.push_back(task);
	} else {
		task->Deactivate();
	}
	TaskAdded(task);
	return task;
}

IUnitTask* CBuilderManager::Enqueue(const TaskB::SServBTask& ti)
{
	IUnitTask* task;

	switch (ti.type) {
		case IBuilderTask::BuildType::PATROL: {
			task = new CBPatrolTask(this, ti.priority, ti.position, ti.timeout);
		} break;
		case IBuilderTask::BuildType::GUARD: {
			task = new CBGuardTask(this, ti.priority, ti.target, ti.isInterrupt, ti.timeout);
		} break;
		case IBuilderTask::BuildType::COMBAT: {
			task = new CCombatTask(this, ti.powerMod);
		} break;
		default:
		case IBuilderTask::BuildType::WAIT: {
			task = new CBWaitTask(this, ti.timeout);
		} break;
	}

	updateTasks.push_back(task);
	TaskAdded(task);
	return task;
}

CRetreatTask* CBuilderManager::EnqueueRetreat()
{
	CRetreatTask* task = new CRetreatTask(this);
	updateTasks.push_back(task);
	TaskAdded(task);
	return task;
}

void CBuilderManager::AssignTask(CCircuitUnit* unit, IUnitTask* task)
{
	ITaskModule::AssignTask(unit, task);
	static_cast<CBuilderScript*>(script)->TaskAssigned(unit);
}

void CBuilderManager::AssignTask(CCircuitUnit* unit)
{
	ITaskModule::AssignTask(unit);
	static_cast<CBuilderScript*>(script)->TaskAssigned(unit);
}

const char* barbAbortWhy = nullptr;  // batch18o [FAC ABORT] reason of the next AbortTask - test-only - REMOVE BEFORE UPSTREAM

void CBuilderManager::DequeueTask(IUnitTask* task, bool done)
{

	switch (task->GetType()) {
		case IUnitTask::Type::BUILDER: {
			IBuilderTask* taskB = static_cast<IBuilderTask*>(task);
			if (taskB->GetBuildType() >= IBuilderTask::BuildType::_SIZE_) {
				break;
			}
			std::set<IBuilderTask*>& tasks = buildTasks[static_cast<IBuilderTask::BT>(taskB->GetBuildType())];
			auto it = tasks.find(taskB);
			if (it == tasks.end()) {
				break;
			}
			if (taskB->GetBuildType() == IBuilderTask::BuildType::MEX) {  // batch18q [MEX FLOW]
				SBarbMexFlow& mf = barbMexFlow[circuit->GetSkirmishAIId()];
				if (done) {
					++mf.done;
				} else {
					++mf.dropped;
					mf.droppedStarted += (taskB->GetTarget() != nullptr) ? 1 : 0;
					++mf.why[(barbAbortWhy != nullptr) ? barbAbortWhy : "other"];
				}
				BarbMexFlowLog(circuit);
			}
			if (!done && (taskB->GetBuildType() == IBuilderTask::BuildType::FACTORY) && (taskB->GetTarget() == nullptr)) {  // batch18s
				SBarbLabSites& ls = barbLabSites[circuit->GetSkirmishAIId()];
				const AIFloat3& sp = taskB->GetPosition();
				const char* fsv = getenv("BARB_SAFE_LAB_FAIL_SEC");
				const int failFrames = FRAMES_PER_SEC * (((fsv != nullptr) && (*fsv != 0)) ? atoi(fsv) : 30);
				for (const auto& ch : ls.chosen) {
					if ((ch.first.SqDistance2D(sp) < SQUARE(64.f)) && (circuit->GetLastFrame() - ch.second < failFrames)) {
						bool known = false;
						for (const AIFloat3& b : ls.bad) {
							known |= (b.SqDistance2D(sp) < SQUARE(64.f));
						}
						if (!known) {
							ls.bad.push_back(sp);
							const int fr = circuit->GetLastFrame();
							circuit->LOG("[SAFE LAB] ai=%d t=%d:%02d site %.0f,%.0f failed (%s) - marked bad (%d)",
									circuit->GetSkirmishAIId(), fr / 1800, (fr / 30) % 60, sp.x, sp.z,
									(barbAbortWhy != nullptr) ? barbAbortWhy : "other", (int)ls.bad.size());  // test-only - REMOVE BEFORE UPSTREAM
						}
						break;
					}
				}
			}
			if (!done && (taskB->GetBuildType() == IBuilderTask::BuildType::FACTORY)) {

  // batch18o [FAC ABORT] test-only - REMOVE BEFORE UPSTREAM
				const int fr = circuit->GetLastFrame();
				CCircuitDef* fd = taskB->GetBuildDef();
				const AIFloat3& fp = taskB->GetPosition();
				circuit->LOG("[FAC ABORT] ai=%d t=%d:%02d %s cost=%.0f started=%d builders=%d at %.0f,%.0f why=%s",
						circuit->GetSkirmishAIId(), fr / 1800, (fr / 30) % 60, (fd != nullptr) ? fd->GetDef()->GetName() : "?",
						(fd != nullptr) ? fd->GetCostM() : 0.f, (taskB->GetTarget() != nullptr) ? 1 : 0, (int)taskB->GetAssignees().size(),
						fp.x, fp.z, (barbAbortWhy != nullptr) ? barbAbortWhy : "other");
			}
			switch (taskB->GetBuildType()) {
				case IBuilderTask::BuildType::REPAIR: {

					repairUnits.erase(static_cast<CBRepairTask*>(taskB)->GetTargetId());
				} break;
				case IBuilderTask::BuildType::RECLAIM: {
					reclaimUnits.erase(taskB->GetTarget());
				} break;
				case IBuilderTask::BuildType::RESURRECT: {
				} break;
				default: {
					unfinishedUnits.erase(taskB->GetTarget());
				} break;
			}
			tasks.erase(it);
			buildTasksCount--;
		} break;
		default: break;
	}
	barbAbortWhy = nullptr;  // batch18o
	ITaskModule::DequeueTask(task, done);
}


void CBuilderManager::FallbackTask(CCircuitUnit* unit)
{
	DequeueTask(unit->GetTask());

	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
	IUnitTask* task = Enqueue(TaskB::Patrol(IBuilderTask::Priority::LOW, pos, FRAMES_PER_SEC * 5));
	task->AssignTo(unit);
	task->Start(unit);
	static_cast<CBuilderScript*>(script)->TaskAssigned(unit);
}

bool CBuilderManager::IsBuilderInArea(CCircuitDef* buildDef, const AIFloat3& position) const
{
	if (!geom::is_valid(position)) {  // any-area task
		return true;
	}
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	for (auto& kv : buildAreas) {
		for (auto& kvw : kv.second) {
			if ((kvw.second > 0) && kvw.first->CanBuild(buildDef) &&
				terrainMgr->CanMobileReachAt(kv.first, position, kvw.first->GetBuildDistance()))
			{
				return true;
			}
		}
	}
	return false;
}

bool CBuilderManager::HasFreeAssists(CCircuitUnit* builder) const
{
	CCircuitDef* conDef = builder->GetCircuitDef();
	const auto conTaskCnt = GetTasks(IBuilderTask::BuildType::FACTORY).size() + GetTasks(IBuilderTask::BuildType::NANO).size();
	return (guardCount <= (conTaskCnt == 0 ? assistCount / 2 : 2))
			&& conDef->IsAbleToAssist() && !builder->IsAttrSolo()
			&& (!conDef->IsRoleComm() || ((int)assistCount <= circuit->GetSetupManager()->GetAssistFac()));
}

SBuildChain* CBuilderManager::GetBuildChain(IBuilderTask::BuildType buildType, CCircuitDef* cdef) const
{
	auto it1 = buildChains.find(static_cast<IBuilderTask::BT>(buildType));
	if (it1 == buildChains.end()) {
		return nullptr;
	}
	auto it2 = it1->second.find(cdef);
	if (it2 == it1->second.end()) {
		return nullptr;
	}
	return it2->second;
}

IBuilderTask* CBuilderManager::GetRepairTask(ICoreUnit::Id unitId) const
{
	auto it = repairUnits.find(unitId);
	if (it != repairUnits.end()) {
		return it->second;
	}
	return nullptr;
}

IBuilderTask* CBuilderManager::GetReclaimFeatureTask(const AIFloat3& pos, float radius) const
{
	for (IBuilderTask* t : GetTasks(IBuilderTask::BuildType::RECLAIM)) {
		CBReclaimTask* rt = static_cast<CBReclaimTask*>(t);
		if ((rt->GetTarget() == nullptr) && rt->IsInRange(pos, radius)) {
			return rt;
		}
	}
	return nullptr;
}

IBuilderTask* CBuilderManager::GetResurrectTask(const AIFloat3& pos, float radius) const
{
	for (IBuilderTask* t : GetTasks(IBuilderTask::BuildType::RESURRECT)) {
		CBResurrectTask* rt = static_cast<CBResurrectTask*>(t);
		if (rt->IsInRange(pos, radius)) {
			return rt;
		}
	}
	return nullptr;
}

void CBuilderManager::SetCanUpMex(CCircuitDef* cdef, bool value)
{
	auto it = workerDefs.find(cdef);
	if (it != workerDefs.end()) {
		it->second.canUpMex = value;
	}
}

bool CBuilderManager::CanUpMex(CCircuitDef* cdef) const
{
	auto it = workerDefs.find(cdef);
	return (it != workerDefs.end()) && it->second.canUpMex;
}

void CBuilderManager::SetCanUpGeo(CCircuitDef* cdef, bool value)
{
	auto it = workerDefs.find(cdef);
	if (it != workerDefs.end()) {
		it->second.canUpGeo = value;
	}
}

bool CBuilderManager::CanUpGeo(CCircuitDef* cdef) const
{
	auto it = workerDefs.find(cdef);
	return (it != workerDefs.end()) && it->second.canUpGeo;
}

IUnitTask* CBuilderManager::DefaultMakeTask(CCircuitUnit* unit)
{
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);

	const CCircuitDef* cdef = unit->GetCircuitDef();
	constexpr float POWER_MOD = 1.5f;
	if (cdef->GetPower() > THREAT_MIN) {
		CEnemyInfo* combatTarget = circuit->GetMilitaryManager()->FindBCombatTarget(unit, pos, POWER_MOD, true);
		if ((combatTarget != nullptr) && !CCombatTask::IsCommLeashed(circuit, unit, combatTarget)) {  // [COMM LEASH]
			return Enqueue(TaskB::Combat(POWER_MOD));
		}
	}

	const auto it = costQueries.find(unit);
	std::shared_ptr<IPathQuery> query = (it == costQueries.end()) ? nullptr : it->second;
	if ((query != nullptr) && (query->GetState() != IPathQuery::State::READY)) {  // not ready
		return nullptr;
	}

	CPathFinder* pathfinder = circuit->GetPathfinder();
	std::shared_ptr<IPathQuery> q = pathfinder->CreateCostMapQuery(unit, circuit->GetThreatMap(),
			/*unit->IsAttrBase() ? circuit->GetSetupManager()->GetBasePos() : */pos, cdef->GetPower());
	costQueries[unit] = q;
	pathfinder->RunQuery(circuit->GetScheduler().get(), q);

	if (query == nullptr) {
		return Enqueue(TaskB::Wait(FRAMES_PER_SEC));  // 1st run
	}

	std::shared_ptr<CQueryCostMap> pQuery = std::static_pointer_cast<CQueryCostMap>(query);

	if (cdef->IsRoleComm() && (circuit->GetFactoryManager()->GetFactoryCount() > 0)) {  // hide commander?
		CEnemyManager* enemyMgr = circuit->GetEnemyManager();
		const CSetupManager::SCommInfo::SHide* hide = circuit->GetSetupManager()->GetHide(cdef);
		if (hide != nullptr) {
			if ((frame < hide->frame) || (GetWorkerCount() <= 2)) {
				return MakeCommTask(unit, pQuery.get(), (hide->sqPeaceTaskRad < 0.f) ? std::numeric_limits<float>::max() : hide->sqPeaceTaskRad);  // [SAFE RADIUS]
			}
			if (circuit->GetInflMap()->GetEnemyInflAt(pos) >= hide->threat) {
				dangerTime[unit] = frame;
			}
//			if ((enemyMgr->GetMobileThreat() / circuit->GetAllyTeam()->GetAliveSize() >= hide->threat)
			if ((dangerTime[unit] + dangerHysteresis >= frame)
				|| ((hide->isAir) && (enemyMgr->GetEnemyCost(ROLE_TYPE(AIR)) > 1.f)))
			{
				return MakeCommTask(unit, pQuery.get(), hide->sqDangerTaskRad);
			}
			return MakeCommTask(unit, pQuery.get(), (hide->sqPeaceTaskRad < 0.f) ? std::numeric_limits<float>::max() : hide->sqPeaceTaskRad);  // [SAFE RADIUS]
		}
		return MakeCommTask(unit, pQuery.get(), std::numeric_limits<float>::max());  // [SAFE RADIUS] no hide config
	}
	if (cdef->IsRoleComm()) {  // [SAFE RADIUS] no factory left: stay leashed (factory rebuild is exempt)
		return MakeCommTask(unit, pQuery.get(), std::numeric_limits<float>::max());
	}

	return unit->IsAttrBase()
			? MakeEnergizerTask(unit, pQuery.get())
			: MakeBuilderTask(unit, pQuery.get());
}

IBuilderTask* CBuilderManager::MakeEnergizerTask(CCircuitUnit* unit, const CQueryCostMap* query)
{
	CThreatMap* threatMap = circuit->GetThreatMap();
	threatMap->SetThreatType(unit);
	const IBuilderTask* task = nullptr;
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
//	CTerrainManager::CorrectPosition(pos);

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	economyMgr->MakeEconomyTasks(pos, unit);
	// TODO: Add excess mechanics for lower difficulties, @see MakeBuilderTask

	CMetalManager* metalMgr = circuit->GetMetalManager();
	const CMetalData::Clusters& clusters = metalMgr->GetClusters();

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CInfluenceMap* inflMap = circuit->GetInflMap();
	CPathFinder* pathfinder = circuit->GetPathfinder();

	CCircuitDef* cdef = unit->GetCircuitDef();
	const float maxSpeed = cdef->GetSpeed() / pathfinder->GetSquareSize() * COST_BASE;
	const int buildDistance = std::max<int>(cdef->GetBuildDistance(), pathfinder->GetSquareSize());
	const float buildSqDistance = SQUARE(buildDistance);
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	const float maxSqBaseDist = pos.SqDistance2D(basePos);
	float metric = std::numeric_limits<float>::max();

	constexpr std::array<std::pair<IBuilderTask::BuildType, float>, (int)IBuilderTask::BuildType::_SIZE_> prioTasks = {
		std::make_pair(IBuilderTask::BuildType::ENERGY, SQUARE(10000.f)),
		std::make_pair(IBuilderTask::BuildType::STORE, SQUARE(10000.f)),
		std::make_pair(IBuilderTask::BuildType::FACTORY, SQUARE(10000.f)),
		std::make_pair(IBuilderTask::BuildType::NANO, SQUARE(10000.f)),
		std::make_pair(IBuilderTask::BuildType::MEXUP, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::MEX, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::GEO, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::GEOUP, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::CONVERT, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::PYLON, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::RADAR, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::SONAR, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::BUNKER, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::BIG_GUN, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::DEFENCE, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::REPAIR, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::RECLAIM, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::RESURRECT, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::RECRUIT, SQUARE(2000.f)),
		std::make_pair(IBuilderTask::BuildType::TERRAFORM, SQUARE(2000.f)),
	};

	// [CONV EARLY] batch18g: a base builder takes converter jobs first while energy is not short - one builder at a time
	const char* barbCv = getenv("BARB_CONV_EARLY_CANCEL");  // batch18g4 setting
	const float barbCancel = (barbCv != nullptr) ? (float)atof(barbCv) : 0.05f;
	if (!BarbOff(circuit, "BARB_NO_CONV_EARLY")
		&& (economyMgr->GetEnergyCur() >= economyMgr->GetEnergyStore() * barbCancel))
	{
		economyMgr->BarbConvEarly(unit);  // batch18g4: the base builder makes the job itself, the shared queue may be full


		bool otherOnIt = false;
		for (const IBuilderTask* c : GetTasks(IBuilderTask::BuildType::CONVERT)) {
			for (CCircuitUnit* a : c->GetAssignees()) {
				if (a != unit) {
					otherOnIt = true;
				}
			}
		}
		float bestSq = std::numeric_limits<float>::max();
		for (const IBuilderTask* c : GetTasks(IBuilderTask::BuildType::CONVERT)) {
			if (otherOnIt || !c->CanAssignTo(unit)) {
				continue;
			}
			const AIFloat3& cbp = c->GetPosition();
			const AIFloat3 cPos = geom::is_valid(cbp) ? cbp : pos;
			if ((basePos.SqDistance2D(cPos) > SQUARE(2000.f))
				|| !terrainMgr->CanReachAt(unit, cPos, cdef->GetBuildDistance())
				|| (inflMap->GetInfluenceAt(cPos) < -INFL_EPS))
			{
				continue;
			}
			const float dSq = pos.SqDistance2D(cPos);
			if (dSq < bestSq) {
				bestSq = dSq;
				task = c;
			}
		}
	}

	for (const std::pair<IBuilderTask::BuildType, float>& pair : prioTasks) {
		if (task != nullptr) {  // batch18g: converter job already chosen
			break;
		}
		const float maxSqTaskDist = std::max(maxSqBaseDist, pair.second);

		for (const IBuilderTask* candidate : GetTasks(pair.first)) {
			if (!candidate->CanAssignTo(unit)) {
				continue;
			}

			// Check time-distance to target
			const AIFloat3& bp = candidate->GetPosition();
			AIFloat3 buildPos = geom::is_valid(bp) ? bp : pos;

			if (candidate->GetPriority() == IBuilderTask::Priority::NOW) {
				// Disregard safety
				if (!terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())) {  // ensure that path always exists
					continue;
				}

			} else {

				int index = metalMgr->FindNearestCluster(buildPos);
				const AIFloat3& testPos = (index < 0) ? buildPos : clusters[index].position;
				if ((pos.SqDistance2D(testPos) > pair.second)
					|| (basePos.SqDistance2D(testPos) > maxSqTaskDist)  // take task closer to base, related to con created out of base. TODO: use query->GetCostAt()?
					|| !terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())  // ensure that path always exists
					|| (inflMap->GetInfluenceAt(testPos) < -INFL_EPS))  // safety check
				{
					continue;
				}
			}

			float distCost;
			const float rawSqDist = pos.SqDistance2D(buildPos);
			const bool isClose = rawSqDist < buildSqDistance;
			if (isClose) {
				distCost = sqrtf(rawSqDist) / pathfinder->GetSquareSize() * COST_BASE * 0.5f;
			} else {
				distCost = query->GetCostAt(buildPos, buildDistance);
				if (distCost < 0.f) {  // path blocked by buildings or threat too high
					continue;
				}
			}

			distCost = std::max(distCost, COST_BASE);

			float weight = (static_cast<float>(candidate->GetPriority()) + 1.0f);
			weight = 1.0f / SQUARE(weight);
			bool valid = distCost * weight < metric;

			if (valid && !isClose) {
				CCircuitUnit* target = candidate->GetTarget();
				if (target != nullptr) {
					Unit* tu = target->GetUnit();
					const float maxHealth = tu->GetMaxHealth();
					const float health = tu->GetHealth() - maxHealth * 0.005f;
					const float healthSpeed = maxHealth * candidate->GetBuildPowerM() / candidate->GetCostM();
					valid = ((maxHealth - health) * 0.6f) * maxSpeed > healthSpeed * distCost;
				} else {
					valid = distCost < MAX_TRAVEL_SEC * maxSpeed;
				}
			}

			if (valid) {
				task = candidate;
				metric = distCost * weight;
			}
		}

		if (task != nullptr) {
			break;
		}
	}

	if ((task == nullptr) &&
		((unit->GetTask()->GetType() != IUnitTask::Type::BUILDER) || (static_cast<IBuilderTask*>(unit->GetTask())->GetBuildType() != IBuilderTask::BuildType::GUARD)))
	{
		CCircuitUnit* vip = circuit->GetFactoryManager()->GetClosestFactory(pos);
		if (vip != nullptr) {
			task = EnqueueB(TaskB::Guard(IBuilderTask::Priority::NORMAL, vip, true, FRAMES_PER_SEC * 10));
		} else {
			task = EnqueueB(TaskB::Patrol(IBuilderTask::Priority::LOW, pos, FRAMES_PER_SEC * 5));
		}
	}

	BarbPickProbe(circuit, this, unit, task, 1, query, 0.f);  // batch18c [BOP]
	return const_cast<IBuilderTask*>(task);
}

IBuilderTask* CBuilderManager::MakeCommTask(CCircuitUnit* unit, const CQueryCostMap* query, float sqMaxBaseRange)
{
	const float sqFactoryRange = sqMaxBaseRange;  // [SAFE RADIUS] factory jobs keep the original range
	sqMaxBaseRange = std::min(sqMaxBaseRange, SQUARE(CCombatTask::GetCommSafeRadius(circuit, unit)));  // [SAFE RADIUS]
	CThreatMap* threatMap = circuit->GetThreatMap();
	threatMap->SetThreatType(unit);
	const IBuilderTask* task = nullptr;
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
//	CTerrainManager::CorrectPosition(pos);

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	task = economyMgr->CheckMobileAssistRequired(pos, unit);
	if (task != nullptr) {
		return const_cast<IBuilderTask*>(task);
	}

	{  // batch18o3 [OWN FIVE] commander fallback: a safe spot the workers could not build
		IBuilderTask* barbSpot = economyMgr->BarbHomeSpots(unit);
		if ((barbSpot != nullptr) && barbSpot->CanAssignTo(unit)) {
			return barbSpot;
		}
	}
	economyMgr->MakeEconomyTasks(pos, unit);
	const bool isNotReady = !economyMgr->IsExcessed();


	CMetalManager* metalMgr = circuit->GetMetalManager();
	const CMetalData::Clusters& clusters = metalMgr->GetClusters();

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CInfluenceMap* inflMap = circuit->GetInflMap();
	CPathFinder* pathfinder = circuit->GetPathfinder();

	CCircuitDef* cdef = unit->GetCircuitDef();
	const float maxSpeed = cdef->GetSpeed() / pathfinder->GetSquareSize() * COST_BASE;
	const int buildDistance = std::max<int>(cdef->GetBuildDistance(), pathfinder->GetSquareSize());
	const float buildSqDistance = SQUARE(buildDistance);
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	float metric = std::numeric_limits<float>::max();

	// Help early economy by weights
	const float toBaseDist = pos.distance2D(circuit->GetSetupManager()->GetBasePos());
	const float toCenterDist = pos.distance2D(terrainMgr->GetTerrainCenter());  // circuit->GetEnemyManager()->GetEnemyPos()
	const float baseDivEnemy = toBaseDist / toCenterDist;
	const float enemyDivBase = 1.f / baseDivEnemy;
	const float energyDivMetal = economyMgr->GetAvgEnergyIncome() * economyMgr->GetEcoEM() / economyMgr->GetAvgMetalIncome();
	const float metalDivEnergy = 1.f / energyDivMetal;
	std::array<float, (int)IBuilderTask::BuildType::_SIZE_> taskWeights;
	taskWeights.fill(1.f);
	taskWeights[(int)IBuilderTask::BuildType::ENERGY]  = baseDivEnemy * energyDivMetal * 8.f;
	taskWeights[(int)IBuilderTask::BuildType::DEFENCE] = (inflMap->GetEnemyInflAt(pos) < INFL_EPS) ? enemyDivBase : (baseDivEnemy * 2.f);
	taskWeights[(int)IBuilderTask::BuildType::RADAR]   = enemyDivBase;
	taskWeights[(int)IBuilderTask::BuildType::SONAR]   = enemyDivBase;
	taskWeights[(int)IBuilderTask::BuildType::MEX]     = baseDivEnemy * metalDivEnergy;

	const float barbCommMexR = CCombatTask::GetCommMexRadius(circuit);  // batch18d [COMM MEX]
	const bool barbCommQuiet = CCombatTask::IsCommQuiet(circuit);
	for (const std::set<IBuilderTask*>& tasks : buildTasks) {
		for (const IBuilderTask* candidate : tasks) {
			if (!candidate->CanAssignTo(unit)
				|| (isNotReady
					&& (candidate->GetBuildDef() != nullptr)
					&& (candidate->GetPriority() != IBuilderTask::Priority::NOW)
					&& !((barbCommMexR > 0.f) && (candidate->GetBuildType() == IBuilderTask::BuildType::MEX))))  // batch18d
			{
				continue;
			}
			// [SAFE RADIUS] only factory jobs may ignore the commander's radius
			if ((candidate->GetPriority() == IBuilderTask::Priority::NOW)
				&& (candidate->GetBuildType() != IBuilderTask::BuildType::FACTORY)
				&& geom::is_valid(candidate->GetPosition())
				&& (basePos.SqDistance2D(candidate->GetPosition()) > sqMaxBaseRange))
			{
				continue;
			}
			if ((candidate->GetBuildType() != IBuilderTask::BuildType::FACTORY) && geom::is_valid(candidate->GetPosition())
				&& BarbCommAvoid(circuit, candidate->GetPosition()))  // batch17o6 [COMM AVOID]
			{
				continue;
			}

			// Check time-distance to target
			const AIFloat3& bp = candidate->GetPosition();
			AIFloat3 buildPos = geom::is_valid(bp) ? bp : pos;

			if (candidate->GetPriority() == IBuilderTask::Priority::NOW) {
				// Disregard safety
				if (!terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())) {  // ensure that path always exists
					continue;
				}

			} else {

				int index = metalMgr->FindNearestCluster(buildPos);
				const AIFloat3& testPos = (index < 0) ? buildPos : clusters[index].position;
				const float sqRange = ((candidate->GetBuildType() == IBuilderTask::BuildType::FACTORY)  // [FIRST FACTORY] only the first factory is exempt
						&& (circuit->GetFactoryManager()->GetFactoryCount() == 0)
						&& (!BarbOff(circuit, "BARB_NO_FACTORY_EXEMPT")))  // [FIRST FACTORY TEST] A/B switch - REMOVE BEFORE UPSTREAM
						? sqFactoryRange : sqMaxBaseRange;
				float sqRangeB = ((barbCommMexR > 0.f) && barbCommQuiet  // batch18d [COMM MEX] home-ring extractors
						&& (candidate->GetBuildType() == IBuilderTask::BuildType::MEX)
						&& (inflMap->GetEnemyInflAt(buildPos) < INFL_EPS))
						? std::max(sqRange, SQUARE(barbCommMexR)) : sqRange;
				if ((candidate->GetBuildType() == IBuilderTask::BuildType::MEX)  // batch18k [HOME GROUND] behind base, even home-only
					&& (inflMap->GetEnemyInflAt(buildPos) < INFL_EPS) && CCombatTask::IsHomeGround(circuit, buildPos))
				{
					sqRangeB = std::max(sqRangeB, SQUARE(CCombatTask::GetHomeGroundRadius(circuit)));
				}

				if ((basePos.SqDistance2D(testPos) > sqRangeB)
					|| (basePos.SqDistance2D(buildPos) > sqRangeB)  // [COMM WATCH2] the job itself must be inside too
					|| !terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())  // ensure that path always exists
					|| (inflMap->GetInfluenceAt(testPos) < -INFL_EPS))  // safety check
				{
					continue;
				}
				/*
				 * Essence of MakeCommDangerTask
				 */
//				if ((basePos.SqDistance2D(buildPos) > sqMaxBaseRange)
//					|| !terrainMgr->CanReachAtSafe(unit, buildPos, cdef->GetBuildDistance())  // ensure that path always exists
//					|| (inflMap->GetEnemyInflAt(buildPos) > INFL_EPS))  // safety check
//				{
//					continue;
//				}
			}

			float distCost;
			const float rawSqDist = pos.SqDistance2D(buildPos);
			const bool isClose = rawSqDist < buildSqDistance;
			if (isClose) {
				distCost = sqrtf(rawSqDist) / pathfinder->GetSquareSize() * COST_BASE * 0.5f;
			} else {
				distCost = query->GetCostAt(buildPos, buildDistance);
				if (distCost < 0.f) {  // path blocked by buildings or threat too high
					continue;
				}
			}

			distCost = std::max(distCost, COST_BASE);

			float weight = (static_cast<float>(candidate->GetPriority()) + 1.0f);
			weight = 1.0f / SQUARE(weight) * taskWeights[(int)candidate->GetBuildType()];
			bool valid = distCost * weight < metric;

			if (valid && !isClose) {
				CCircuitUnit* target = candidate->GetTarget();
				if (target != nullptr) {
					Unit* tu = target->GetUnit();
					const float maxHealth = tu->GetMaxHealth();
					const float health = tu->GetHealth() - maxHealth * 0.005f;
					const float healthSpeed = maxHealth * candidate->GetBuildPowerM() / candidate->GetCostM();
					valid = ((maxHealth - health) * 0.6f) * maxSpeed > healthSpeed * distCost;
				} else {
					valid = distCost < MAX_TRAVEL_SEC * maxSpeed;
				}
			}

			if (valid) {
				task = candidate;
				metric = distCost * weight;
			}
		}
	}

	// [COMM WORK] Past the early game an idle commander keeps working inside its safe radius instead of
	// patrolling: with resources to spare it helps the biggest construction under way (T2 lab, fusion...),
	// otherwise it reclaims wrecks and features near base.
	if ((task == nullptr) && (frame > FRAMES_PER_SEC * 60 * 5) && (circuit->GetFactoryManager()->GetFactoryCount() > 0)
		&& (!BarbOff(circuit, "BARB_NO_COMM_WORK")))  // [COMM WORK TEST] A/B switch - REMOVE BEFORE UPSTREAM
	{
		const IBuilderTask* work = nullptr;
		if (!isNotReady) {
			float bestCost = 0.f;
			for (const std::set<IBuilderTask*>& tasks : buildTasks) {
				for (const IBuilderTask* candidate : tasks) {
					if ((candidate->GetBuildType() >= IBuilderTask::BuildType::REPAIR) || (candidate->GetTarget() == nullptr)
						|| (candidate->GetCostM() <= bestCost) || !candidate->CanAssignTo(unit))
					{
						continue;
					}
					const AIFloat3& cp = candidate->GetPosition();
					if (geom::is_valid(cp) && (basePos.SqDistance2D(cp) <= sqMaxBaseRange)
						&& terrainMgr->CanReachAt(unit, cp, cdef->GetBuildDistance()))
					{
						work = candidate;
						bestCost = candidate->GetCostM();
					}
				}
			}
		}
		if (work == nullptr) {
			IBuilderTask* rt = economyMgr->UpdateReclaimTasks(pos, unit);
			if ((rt != nullptr) && geom::is_valid(rt->GetPosition()) && (basePos.SqDistance2D(rt->GetPosition()) <= sqMaxBaseRange)
				&& rt->CanAssignTo(unit))
			{
				work = rt;
			}
		}
		if (work != nullptr) {
			fprintf(stderr, "[COMM WORK LOG] ai=%d frame=%d type=%d costM=%.0f dist=%.0f\n", circuit->GetSkirmishAIId(), frame,
					(int)work->GetBuildType(), work->GetCostM(), basePos.distance2D(work->GetPosition()));  // [COMM WORK LOG] - REMOVE BEFORE UPSTREAM
			task = work;
		}
	}

	if ((task == nullptr) &&
		((unit->GetTask()->GetType() != IUnitTask::Type::BUILDER) || (static_cast<IBuilderTask*>(unit->GetTask())->GetBuildType() != IBuilderTask::BuildType::GUARD)))
	{
		// [SAFE RADIUS] idle commander stays home: guard the factory nearest to base if it is inside the radius, else patrol at base
		CCircuitUnit* vip = circuit->GetFactoryManager()->GetClosestFactory(basePos);
		if ((vip != nullptr) && (vip->GetPos(circuit->GetLastFrame()).SqDistance2D(basePos) <= sqMaxBaseRange)) {
			task = EnqueueB(TaskB::Guard(IBuilderTask::Priority::NORMAL, vip, true, FRAMES_PER_SEC * 60));
		} else {
			task = EnqueueB(TaskB::Patrol(IBuilderTask::Priority::LOW, basePos, FRAMES_PER_SEC * 5));
		}
	}

	{  // [HGCHK] batch18k2 test-only: why extractor jobs beyond the normal radius were (not) given - REMOVE BEFORE UPSTREAM
		struct SHg { int last = 0, n = 0, assign = 0, notHG = 0, notHGm = 0, infl = 0, unsafe = 0, reach = 0, ok = 0, picked = 0, inR = 0, calls = 0; };
		static std::map<int, SHg> barbHg;
		SHg& hc = barbHg[circuit->GetSkirmishAIId()];
		++hc.calls;
		const float hgR = CCombatTask::GetHomeGroundRadius(circuit);
		for (const IBuilderTask* c : buildTasks[(int)IBuilderTask::BuildType::MEX]) {
			const AIFloat3& cp = c->GetPosition();
			if (!geom::is_valid(cp) || (basePos.SqDistance2D(cp) > SQUARE(hgR))) {
				continue;
			}
			++hc.inR;
			if (basePos.SqDistance2D(cp) <= sqMaxBaseRange) {
				continue;
			}
			++hc.n;
			if (c == task) {
				++hc.picked;
			}
			const int ci = metalMgr->FindNearestCluster(cp);
			const AIFloat3& tp = (ci < 0) ? cp : clusters[ci].position;
			const bool hgS = CCombatTask::IsHomeGround(circuit, cp);
			if (hgS && !CCombatTask::IsHomeGround(circuit, cp, true)) {
				++hc.notHGm;  // only enemy units are closer: 18k refused it, 18k2 allows it
			}
			if (!c->CanAssignTo(unit)) {
				++hc.assign;
			} else if (!hgS) {
				++hc.notHG;
			} else if (inflMap->GetEnemyInflAt(cp) >= INFL_EPS) {
				++hc.infl;
			} else if (inflMap->GetInfluenceAt(tp) < -INFL_EPS) {
				++hc.unsafe;
			} else if (!terrainMgr->CanReachAt(unit, cp, cdef->GetBuildDistance())) {
				++hc.reach;
			} else {
				++hc.ok;
			}
		}
		if (frame - hc.last >= FRAMES_PER_SEC * 30) {
			circuit->LOG("[HGCHK] ai=%d t=%d:%02d calls=%d radius=%.0f inR=%d n=%d | assign=%d notHG=%d (notHGm=%d) infl=%d unsafe=%d reach=%d ok=%d picked=%d",
					circuit->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60, hc.calls, sqrtf(sqMaxBaseRange), hc.inR, hc.n,
					hc.assign, hc.notHG, hc.notHGm, hc.infl, hc.unsafe, hc.reach, hc.ok, hc.picked);
			hc = SHg();
			hc.last = frame;
		}
	}
	if ((task != nullptr) && (task->GetBuildType() == IBuilderTask::BuildType::MEX) && geom::is_valid(task->GetPosition())
		&& (basePos.SqDistance2D(task->GetPosition()) > sqMaxBaseRange) && CCombatTask::IsHomeGround(circuit, task->GetPosition()))
	{  // [HOME GROUND] batch18k test-only log - REMOVE BEFORE UPSTREAM

		static std::set<const void*> barbHgLogged;
		if (barbHgLogged.insert((const void*)task).second) {
			circuit->LOG("[HOME GROUND] ai=%d t=%d:%02d mex at %.0f from base (radius %.0f, quiet=%d)", circuit->GetSkirmishAIId(),
					frame / 1800, (frame / 30) % 60, basePos.distance2D(task->GetPosition()), sqrtf(sqMaxBaseRange), barbCommQuiet ? 1 : 0);
		}
	}
	BarbPickProbe(circuit, this, unit, task, 0, query,
			((barbCommMexR > 0.f) && barbCommQuiet) ? std::max(sqMaxBaseRange, SQUARE(barbCommMexR)) : sqMaxBaseRange);  // batch18c [BOP]; batch18d

	return const_cast<IBuilderTask*>(task);
}

IBuilderTask* CBuilderManager::MakeBuilderTask(CCircuitUnit* unit, const CQueryCostMap* query)
{
	CThreatMap* threatMap = circuit->GetThreatMap();
	threatMap->SetThreatType(unit);
	const IBuilderTask* task = nullptr;
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
//	CTerrainManager::CorrectPosition(pos);

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	task = economyMgr->CheckMobileAssistRequired(pos, unit);
	if (task != nullptr) {
		return const_cast<IBuilderTask*>(task);
	}

	// [REZ FIRST] a unit that can resurrect but not build looks for the nearest safe wreck before anything else
	if (unit->GetCircuitDef()->IsAbleToResurrect() && !unit->GetCircuitDef()->IsBuilder()
		&& (!BarbOff(circuit, "BARB_NO_REZ_FIRST")))  // A/B switch - REMOVE BEFORE UPSTREAM
	{
		IBuilderTask* rezTask = economyMgr->UpdateReclaimTasks(pos, unit);  // near only: bounded travel and CPU
		static std::map<int, std::pair<int, int>> rezLog;  // [REZ LOG] ai -> (picked, last minute) test-only
		std::pair<int, int>& rl = rezLog[circuit->GetSkirmishAIId()];
		if ((rezTask != nullptr) && (rezTask->GetBuildType() == IBuilderTask::BuildType::RESURRECT) && rezTask->CanAssignTo(unit)) {
			++rl.first;
			task = rezTask;
		}
		if (frame / (FRAMES_PER_SEC * 60) != rl.second) {
			rl.second = frame / (FRAMES_PER_SEC * 60);
			circuit->LOG("[REZ LOG] ai=%d min=%d picked=%d rezTasks=%d", circuit->GetSkirmishAIId(), rl.second, rl.first,
					(int)GetTasks(IBuilderTask::BuildType::RESURRECT).size());
		}
		if (task != nullptr) {
			return const_cast<IBuilderTask*>(task);
		}
	}

	{  // batch18o2 [OWN FIVE] + [CONTEST ONE] the worker that asked takes the safe-spot (or contest) job itself
		IBuilderTask* barbSpot = economyMgr->BarbHomeSpots(unit);
		if ((barbSpot != nullptr) && barbSpot->CanAssignTo(unit)) {
			return barbSpot;
		}
	}
	// FIXME: MakeEconomyTasks doesn't check CanAssignTo() and may create task irrelevant for unit
	/*task = */economyMgr->MakeEconomyTasks(pos, unit);

//	if (task != nullptr) {
//		return const_cast<IBuilderTask*>(task);
//	}

	const bool isStalling = economyMgr->IsMetalEmpty() &&
							(economyMgr->GetAvgMetalIncome() * 1.2f < economyMgr->GetMetalPull()) &&
							(metalPull > economyMgr->GetPullMtoS() * circuit->GetFactoryManager()->GetMetalPull());
	const bool isNotReady = !economyMgr->IsExcessed() || isStalling/* || economyMgr->IsEnergyStalling()*/;

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CInfluenceMap* inflMap = circuit->GetInflMap();
	CPathFinder* pathfinder = circuit->GetPathfinder();

	CCircuitDef* cdef = unit->GetCircuitDef();
	const float maxThreat = threatMap->GetUnitPower(unit);
	std::function<bool (const AIFloat3&)> checkThreat;
	if (cdef->IsAbleToFly()) {
		checkThreat = [threatMap, maxThreat](const AIFloat3& pos) {
			return threatMap->GetThreatAt(pos) > maxThreat;
		};
	} else {
		checkThreat = [threatMap, maxThreat](const AIFloat3& pos) {
			return threatMap->GetThreatAt(pos) > maxThreat || threatMap->GetBuilderThreatAt(pos) > maxThreat;
		};
	}
	const float maxSpeed = cdef->GetSpeed() / pathfinder->GetSquareSize() * COST_BASE;
	const int buildDistance = std::max<int>(cdef->GetBuildDistance(), pathfinder->GetSquareSize());
	const float buildSqDistance = SQUARE(buildDistance);
	float metric = std::numeric_limits<float>::max();
	for (const std::set<IBuilderTask*>& tasks : buildTasks) {
		for (const IBuilderTask* candidate : tasks) {
			if (!candidate->CanAssignTo(unit)
				|| (isNotReady
					&& (candidate->GetPriority() != IBuilderTask::Priority::NOW)
					&& (candidate->GetBuildDef() != nullptr)
					&& !economyMgr->IsIgnoreStallingPull(candidate)))
			{
				continue;
			}

			// Check time-distance to target
			const AIFloat3& bp = candidate->GetPosition();
			AIFloat3 buildPos = geom::is_valid(bp) ? bp : pos;

			if (candidate->GetPriority() == IBuilderTask::Priority::NOW) {
				// Disregard safety
				if (!terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())) {  // ensure that path always exists
					continue;
				}

			} else {

				CCircuitDef* buildDef = candidate->GetBuildDef();
				const float buildThreat = (buildDef != nullptr) ? buildDef->GetPower() : 0.f;
				if (!terrainMgr->CanReachAt(unit, buildPos, cdef->GetBuildDistance())  // ensure that path always exists
					|| ((buildThreat < THREAT_MIN) && checkThreat(buildPos) && (inflMap->GetInfluenceAt(buildPos) < -INFL_EPS)))  // safety check
				{
					continue;
				}
			}

			float distCost;
			const float rawSqDist = pos.SqDistance2D(buildPos);  // TODO: add target's radius to rawSqDist
			const bool isClose = rawSqDist < buildSqDistance;
			if (rawSqDist < buildSqDistance) {
				distCost = sqrtf(rawSqDist) / pathfinder->GetSquareSize() * COST_BASE * 0.5f;
			} else {
				distCost = query->GetCostAt(buildPos, buildDistance);
				if (distCost < 0.f) {  // path blocked by buildings or threat too high
					continue;
				}
			}

			distCost = std::max(distCost, COST_BASE);

			float weight = (static_cast<float>(candidate->GetPriority()) + 1.0f);
			weight = 1.0f / SQUARE(weight);
			bool valid = distCost * weight < metric;

			if (valid && !isClose) {
				CCircuitUnit* target = candidate->GetTarget();
				if (target != nullptr) {
					// BA: float time_to_build = targetDef->GetBuildTime() / workerDef->GetBuildSpeed();
					Unit* tu = target->GetUnit();
					const float maxHealth = tu->GetMaxHealth();
					const float health = tu->GetHealth() - maxHealth * 0.005f;
					const float healthSpeed = maxHealth * candidate->GetBuildPowerM() / candidate->GetCostM();
					valid = ((maxHealth - health) * 0.6f) * maxSpeed > healthSpeed * distCost;
				} else {
					// valid = distCost < MAX_TRAVEL_SEC * maxSpeed;  // NOTE: distCost was too high in sectors occupied by structure
				}
			}

			if (valid) {
				task = candidate;
				metric = distCost * weight;
			}
		}
	}

	if (task == nullptr) {
		if ((unit->GetTask() != idleTask) || isNotReady) {
			return nullptr;  // current task is in danger or unreachable
		}
		task = CreateBuilderTask(pos, unit);
	}

	BarbPickProbe(circuit, this, unit, task, 2, query, 0.f);  // batch18c [BOP]
	return const_cast<IBuilderTask*>(task);
}

IBuilderTask* CBuilderManager::CreateBuilderTask(const AIFloat3& position, CCircuitUnit* unit)
{
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	if (terrainMgr->IsZoneAlly(position)) {
		return EnqueueB(TaskB::Patrol(IBuilderTask::Priority::LOW, position, FRAMES_PER_SEC * 10));
	}

	CEconomyManager* ecoMgr = circuit->GetEconomyManager();
	CEconomyManager::BarbESrc(circuit->GetSkirmishAIId(), 4);  // batch18i [EGATE] idle fallback
	IBuilderTask* task = ecoMgr->UpdateEnergyTasks(position, unit);
	if (task != nullptr) {
		return task;
	}
	task = ecoMgr->UpdateReclaimTasks(position, unit, false);

//	if (task != nullptr) {
//		return task;
//	}

	// FIXME: Eco rules. It should never get here
	CMilitaryManager* militaryMgr = circuit->GetMilitaryManager();
	const float energyIncome = ecoMgr->GetAvgEnergyIncome() * ecoMgr->GetEcoFactor();
	const float metalIncome = std::min(ecoMgr->GetAvgMetalIncome() * ecoMgr->GetEcoFactor(), energyIncome);
	if ((metalIncome >= super.minIncome) && (energyIncome * ecoMgr->GetEcoEM() >= super.minIncome)) {
		CCircuitDef* buildDef = militaryMgr->GetBigGunDef();
		if ((buildDef != nullptr) && (buildDef->GetCostM() < super.maxTime * metalIncome)
			&& ((buildDef->GetWeaponDef() == nullptr) || (energyIncome > buildDef->GetWeaponDef()->GetCostE() * 2)))
		{
			const std::set<IBuilderTask*>& tasks = GetTasks(IBuilderTask::BuildType::BIG_GUN);
			if (tasks.empty()) {
				if (buildDef->IsAvailable(circuit->GetLastFrame())
					&& militaryMgr->IsNeedBigGun(buildDef)
					&& unit->GetCircuitDef()->CanBuild(buildDef))
				{
					AIFloat3 pos = militaryMgr->GetBigGunPos(buildDef);
					return Enqueue(TaskB::Common(IBuilderTask::BuildType::BIG_GUN,
								   IBuilderTask::Priority::NORMAL, buildDef, pos));
				}
			} else if (unit->GetCircuitDef()->CanBuild(buildDef)) {
				return *tasks.begin();
			}
		}
	}

	CCircuitUnit* vip = unit->GetCircuitDef()->IsAbleToAssist()
			? circuit->GetFactoryManager()->GetClosestFactory(position)
			: militaryMgr->GetClosestLeader({IFighterTask::FightType::ATTACK, IFighterTask::FightType::DEFEND}, position);
	if (vip != nullptr) {
		return EnqueueB(TaskB::Guard(IBuilderTask::Priority::NORMAL, vip, true, FRAMES_PER_SEC * 60));
	}

	CSetupManager* setupMgr = circuit->GetSetupManager();
	if (setupMgr->GetCommander() != nullptr) {
		return EnqueueB(TaskB::Guard(IBuilderTask::Priority::LOW, setupMgr->GetCommander(), true, FRAMES_PER_SEC * 20));
	}
	return EnqueueB(TaskB::Patrol(IBuilderTask::Priority::LOW, position, FRAMES_PER_SEC * 20));
}

void CBuilderManager::AddBuildList(CCircuitUnit* unit, int hiddenDefs)
{
	CCircuitDef* cDef = unit->GetCircuitDef();
	if (cDef->GetCount() - hiddenDefs > 1) {
		return;
	}

	const std::unordered_set<CCircuitDef::Id>& buildOptions = cDef->GetBuildOptions();
	std::set<CCircuitDef*> buildDefs;
	for (CCircuitDef::Id build : buildOptions) {
		CCircuitDef* cdef = circuit->GetCircuitDef(build);
		if (cdef->GetBuildCount() == 0) {
			buildDefs.insert(cdef);
		}
		cdef->IncBuild();
	}

	if (!buildDefs.empty()) {
		circuit->GetEconomyManager()->AddEconomyDefs(buildDefs);
		circuit->GetMilitaryManager()->AddSensorDefs(buildDefs);
	}
}

void CBuilderManager::RemoveBuildList(CCircuitUnit* unit, int hiddenDefs)
{
	CCircuitDef* cDef = unit->GetCircuitDef();
	if (cDef->GetCount() - hiddenDefs > 1) {
		return;
	}

	const std::unordered_set<CCircuitDef::Id>& buildOptions = cDef->GetBuildOptions();
	std::set<CCircuitDef*> buildDefs;
	for (CCircuitDef::Id build : buildOptions) {
		CCircuitDef* cdef = circuit->GetCircuitDef(build);
		cdef->DecBuild();
		if (cdef->GetBuildCount() == 0) {
			buildDefs.insert(cdef);
		}
	}

	if (!buildDefs.empty()) {  // throws exception on set::erase otherwise
		circuit->GetEconomyManager()->RemoveEconomyDefs(buildDefs);
		circuit->GetMilitaryManager()->RemoveSensorDefs(buildDefs);
	}
}

void CBuilderManager::Watchdog()
{
	ZoneScopedN(__PRETTY_FUNCTION__);

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	Resource* metalRes = economyMgr->GetMetalRes();
	// somehow workers get stuck
	for (CCircuitUnit* worker : workers) {
		if (CCircuitUnit::ETaskState::EXECUTE != worker->GetTaskState()) {  // FIXME: Doesn't deal with Reclaim and Resurrect of Features
			continue;
		}
		IUnitTask* task = worker->GetTask();
		bool isLost = !circuit->GetCallback()->Unit_HasCommands(worker->GetId());
		if (!isLost && (task->GetType() == IUnitTask::Type::BUILDER)) {
			IBuilderTask* taskB = static_cast<IBuilderTask*>(task);
			Unit* u = worker->GetUnit();
			if (u->GetVel().SqLength2D() < 1e-3f) {  // FIXME: turn in-place may produce false-positive
				if ((taskB->GetBuildType() == IBuilderTask::BuildType::RECLAIM) && (taskB->GetTarget() != nullptr)) {
					const AIFloat3& pos = worker->GetPos(circuit->GetLastFrame());
					const float objRadius = taskB->GetTarget()->GetCircuitDef()->GetRadius();
					isLost = taskB->GetPosition().SqDistance2D(pos) > SQUARE(worker->GetCircuitDef()->GetBuildDistance() + objRadius);
				} else if (!worker->IsWaiting() && (taskB->GetBuildDef() != nullptr) && (u->GetResourceUse(metalRes) < 1e-3f)) {
					const AIFloat3& pos = worker->GetPos(circuit->GetLastFrame());
					const float objRadius = taskB->GetBuildDef()->GetRadius();
					isLost = taskB->GetPosition().SqDistance2D(pos) > SQUARE(worker->GetCircuitDef()->GetBuildDistance() + objRadius);
				}
			}
		}
		if (isLost) {
			task->OnUnitMoveFailed(worker);
		}
	}

	// find unfinished abandoned buildings
	float maxCost = MAX_BUILD_SEC * std::min(economyMgr->GetAvgMetalIncome(), buildPower) * economyMgr->GetEcoFactor();
	// TODO: Include special units
	for (auto& kv : circuit->GetTeamUnits()) {
		CCircuitUnit* unit = kv.second;
		if (!unit->GetCircuitDef()->IsMobile()
			&& (unfinishedUnits.find(unit) == unfinishedUnits.end())
			&& (repairUnits.find(unit->GetId()) == repairUnits.end())
			&& (reclaimUnits.find(unit) == reclaimUnits.end()))
		{
			Unit* u = unit->GetUnit();
			if (!unit->IsFinished()) {  // u->IsBeingBuilt()
				float maxHealth = u->GetMaxHealth();
				float buildPercent = (maxHealth - u->GetHealth()) / maxHealth;
				CCircuitDef* cdef = unit->GetCircuitDef();
				if ((cdef->GetBuildTime() * buildPercent < maxCost) || cdef->IsMex() || (*cdef == *terraDef)) {
					Enqueue(TaskB::Repair(IBuilderTask::Priority::NORMAL, unit));
				} else {
					Enqueue(TaskB::Reclaim(IBuilderTask::Priority::NORMAL, unit));
				}
//			} else if (u->GetHealth() < u->GetMaxHealth()) {
//				Enqueue(TaskB::Repair(IBuilderTask::Priority::NORMAL, unit));
			}
		}
	}
}

void CBuilderManager::UpdateAreaUsers()
{
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	buildAreas.clear();
	for (auto mtId : workerMobileTypes) {
		for (auto& area : terrainMgr->GetMobileTypeById(mtId)->area) {
			buildAreas[&area] = std::map<CCircuitDef*, int>();
		}
	}
	buildAreas[nullptr] = std::map<CCircuitDef*, int>();  // air

	for (auto& kv : circuit->GetTeamUnits()) {
		CCircuitUnit* unit = kv.second;
		if (workerDefs.find(unit->GetCircuitDef()) != workerDefs.end()) {
			++buildAreas[unit->GetArea()][unit->GetCircuitDef()];
		}
	}

	std::set<IBuilderTask*> removeTasks;
	for (auto& tasks : buildTasks) {
		for (IBuilderTask* task : tasks) {
			CCircuitDef* cdef = task->GetBuildDef();
			if ((cdef != nullptr) && (task->GetTarget() == nullptr) && !IsBuilderInArea(cdef, task->GetPosition())) {
				removeTasks.insert(task);
			}
		}
	}
	for (IBuilderTask* task : removeTasks) {
		barbAbortWhy = "no-builder-in-area";  // batch18o
		AbortTask(task);
	}

}

void CBuilderManager::Load(std::istream& is)
{
	/*
	 * Restore data
	 */
	for (size_t i = 0; i < buildTasks.size(); ++i) {
		uint32_t size;
		utils::binary_read(is, size);
#ifdef DEBUG_SAVELOAD
		circuit->LOG("%s | buildType=%i | size=%i", __PRETTY_FUNCTION__, i, size);
#endif
		for (unsigned j = 0; j < size; ++j) {
			IBuilderTask* task = nullptr;
			bool isGeneric = false;
			utils::binary_read(is, isGeneric);
			if (isGeneric) {
				task = new CBGenericTask(this, IBuilderTask::BuildType(i));
			} else switch (IBuilderTask::BuildType(i)) {
				case IBuilderTask::BuildType::FACTORY: {
					task = new CBFactoryTask(this);
				} break;
				case IBuilderTask::BuildType::NANO: {
					task = new CBNanoTask(this);
				} break;
				case IBuilderTask::BuildType::STORE: {
					task = new CBStoreTask(this);
				} break;
				case IBuilderTask::BuildType::PYLON: {
					task = new CBPylonTask(this);
				} break;
				case IBuilderTask::BuildType::ENERGY: {
					task = new CBEnergyTask(this);
				} break;
				case IBuilderTask::BuildType::GEO: {
					task = new CBGeoTask(this);
				} break;
//				case IBuilderTask::BuildType::GEOUP: {
//				} break;
				case IBuilderTask::BuildType::DEFENCE: {
					task = new CBDefenceTask(this);
				} break;
				case IBuilderTask::BuildType::BUNKER: {
					task = new CBBunkerTask(this);
				} break;
				case IBuilderTask::BuildType::BIG_GUN: {
					task = new CBBigGunTask(this);
				} break;
				case IBuilderTask::BuildType::RADAR: {
					task = new CBRadarTask(this);
				} break;
				case IBuilderTask::BuildType::SONAR: {
					task = new CBSonarTask(this);
				} break;
				case IBuilderTask::BuildType::CONVERT: {
					task = new CBConvertTask(this);
				} break;
				case IBuilderTask::BuildType::MEX: {
					task = new CBMexTask(this);
				} break;
				case IBuilderTask::BuildType::MEXUP: {
					task = new CBMexUpTask(this);
				} break;
				case IBuilderTask::BuildType::REPAIR: {
					task = new CBRepairTask(this);
				} break;
				case IBuilderTask::BuildType::RECLAIM: {
					task = new CBReclaimTask(this);
				} break;
				case IBuilderTask::BuildType::RESURRECT: {
					task = new CBResurrectTask(this);
				} break;
				case IBuilderTask::BuildType::TERRAFORM: {
					task = new CBTerraformTask(this);
				} break;
				default: break;
			}
			if (task != nullptr) {
				const bool isValid = is >> *task;
				buildTasks[i].insert(task);
				buildTasksCount++;
				updateTasks.push_back(task);
				if (!isValid) {
#ifdef DEBUG_SAVELOAD
					circuit->LOG("Invalid task");
#endif
					AbortTask(task);
				}
			}
		}
	}
}

void CBuilderManager::Save(std::ostream& os) const
{
	/*
	 * Save tasks
	 */
	for (size_t i = 0; i < buildTasks.size(); ++i) {
		const std::set<IBuilderTask*>& tasks = buildTasks[i];
		uint32_t size = tasks.size();
		if ((size > 0) && ((*tasks.begin())->GetBuildType() == IBuilderTask::BuildType::PYLON)) {
			// FIXME: Get pylon's link
			size = 0;
			utils::binary_write(os, size);
#ifdef DEBUG_SAVELOAD
			circuit->LOG("%s | buildType=%i | size=%i", __PRETTY_FUNCTION__, i, size);
#endif
			continue;
		}

		utils::binary_write(os, size);
#ifdef DEBUG_SAVELOAD
		circuit->LOG("%s | buildType=%i | size=%i", __PRETTY_FUNCTION__, i, size);
#endif
		for (const IBuilderTask* task : tasks) {
			utils::binary_write(os, task->IsGeneric());
			os << *task;
		}
	}
}

#ifdef DEBUG_VIS
void CBuilderManager::Log()
{
	for (const std::set<IBuilderTask*>& tasks : buildTasks) {
		for (const IBuilderTask* task : tasks) {
			std::string desc = (task->GetBuildDef() != nullptr) ? task->GetBuildDef()->GetDef()->GetName() : "?";
			desc += utils::int_to_string(static_cast<int>(task->GetBuildType()), "|%i");
			circuit->GetDrawer()->AddPoint(task->GetPosition(), desc.c_str());
		}
	}
}
#endif

} // namespace circuit
