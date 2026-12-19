/*
 * FactoryManager.cpp
 *
 *  Created on: Dec 1, 2014
 *      Author: rlcevg
 */

#include "module/FactoryManager.h"
#include "module/EconomyManager.h"
#include "module/BuilderManager.h"
#include "module/MilitaryManager.h"
#include "resource/MetalManager.h"
#include "scheduler/Scheduler.h"
#include "script/FactoryScript.h"
#include "setup/SetupManager.h"
#include "task/builder/CombatTask.h"  // [THREAT PROD]
#include <set>  // batch14 [ZERO POWER]
#include <algorithm>  // batch14b
#include "unit/enemy/EnemyManager.h"  // [AIR ENDGAME]
#include "terrain/TerrainManager.h"
#include "task/NilTask.h"
#include "task/IdleTask.h"
#include "task/static/WaitTask.h"
#include "task/static/RepairTask.h"
#include "task/static/ReclaimTask.h"
#include "task/static/PatrolTask.h"
#include "unit/FactoryData.h"
#include "CircuitAI.h"
#include <cstring>  // [PER-AI SWITCH]
#include <string>  // [PER-AI SWITCH]
#include "util/GameAttribute.h"
#include "util/Utils.h"
#include "util/Profiler.h"
#include "json/json.h"
#include "Game.h" // [SCOUT QUOTA]
#include <cmath>  // [SCOUT QUOTA]
#include <cstdio>  // [SCOUT QUOTA]
#include <cstdlib>  // [SCOUT QUOTA]
#include <map>  // [SCOUT QUOTA]

#include "spring/SpringCallback.h"
#include "spring/SpringMap.h"

#include "AIFloat3.h"
#include "AISCommands.h"
#include "Feature.h"
#include "Log.h"
#include "map/MapManager.h"  // batch18p [OPENING]
#include "unit/enemy/EnemyUnit.h"  // batch18p
#include "terrain/TerrainData.h"  // batch18p


namespace circuit {
float BarbAirReturn(CCircuitAI* c, int* n);  // CircuitAI.cpp batch17g [AIR THROTTLE]
bool BarbAirDefend(CCircuitAI* c);  // EnemyManager.cpp batch17o5b [AIR RESPONSE]
float BarbAirSeenNow(CCircuitAI* c);  // EnemyManager.cpp batch17o5b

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
using namespace terrain;

float BarbEnemyAirCost(CCircuitAI* circuit, float total);  // [AIR FADE] MilitaryManager.cpp
bool BarbBpShort(CCircuitAI* circuit, int queued);  // [BP TARGET] EconomyManager.cpp

// [SCOUT QUOTA] opening scouts are a fixed count, not a share of production (A/B: BARB_NO_SCOUT_QUOTA)
static std::map<const CCircuitAI*, int> barbScoutsOrdered;
static bool BarbIsScout(CCircuitDef* bd)
{
	return (bd != nullptr) && (bd->GetMainRole() == ROLE_TYPE(SCOUT));
}
static int BarbScoutQuota(CCircuitAI* circuit)
{
	const int players = std::max(2, circuit->GetGame()->GetTeams() - 1);  // minus Gaia
	const float area = (float)CTerrainManager::GetTerrainWidth() * CTerrainManager::GetTerrainHeight();
	return (sqrtf(area / players) >= 2500.f) ? 2 : 1;  // room per player: crowded -> 1 scout, spacious -> 2
}
static bool BarbScoutQuotaOn(CCircuitAI* circuit)
{
	return (!BarbOff(circuit, "BARB_NO_SCOUT_QUOTA")) && (circuit->GetLastFrame() < FRAMES_PER_SEC * 60 * 10);
}
static bool BarbScoutBlocked(CCircuitAI* circuit, CCircuitDef* bd)
{
	return BarbScoutQuotaOn(circuit) && BarbIsScout(bd) && (barbScoutsOrdered[circuit] >= BarbScoutQuota(circuit));
}
// [HEAVY CORE] the first 2 combat units are heavies: they anchor the early defence (A/B: BARB_NO_HEAVY_CORE)
static std::map<const CCircuitAI*, int> barbHeaviesOrdered;
// [HEAVY SHARE] batch18j: keep a share of heavies in the early army (A/B: BARB_NO_HEAVY_SHARE)
static std::map<const CCircuitAI*, int> barbHvAll;  // heavies ordered (forced or from the mix)
static std::map<const CCircuitAI*, int> barbCbAll;  // combat units ordered
static float BarbHvEnv(const char* key, float def)
{
	const char* v = getenv(key);
	return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : def;
}
static bool BarbHeavyShareOn(CCircuitAI* circuit)
{
	return !BarbOff(circuit, "BARB_NO_HEAVY_SHARE") && !BarbOff(circuit, "BARB_NO_HEAVY_CORE")
		&& (circuit->GetLastFrame() < FRAMES_PER_SEC * 60 * BarbHvEnv("BARB_HEAVY_MIN", 10.f));
}
static std::map<const CCircuitAI*, bool> barbMixShort;  // batch18j2: this factory's mix is short of heavies
static bool BarbHeavyShareDue(CCircuitAI* circuit)
{
	const auto ms = barbMixShort.find(circuit);
	if ((ms != barbMixShort.end()) && !ms->second && (BarbHvEnv("BARB_HEAVY_SHARE_ALWAYS", 0.f) <= 0.f)) {
		return false;  // batch18j2: the mix already brings enough heavies
	}
	return BarbHeavyShareOn(circuit)

		&& ((float)barbHvAll[circuit] < BarbHvEnv("BARB_HEAVY_SHARE", 0.33f) * (float)(barbCbAll[circuit] + 1));
}
static bool BarbHeavyCoreWanted(CCircuitAI* circuit)
{
	if (BarbHeavyShareDue(circuit)) {  // batch18j
		return true;
	}
	return (!BarbOff(circuit, "BARB_NO_HEAVY_CORE")) && (circuit->GetLastFrame() < FRAMES_PER_SEC * 60 * 10)
		&& (barbHeaviesOrdered[circuit] < 2);
}

static bool BarbIsHeavyCandidate(CCircuitDef* bd)
{
	return bd->IsMobile() && bd->IsAttacker() && !bd->IsAbleToFly() && !bd->IsRoleBuilder() && !bd->IsRoleComm()
		&& !BarbIsScout(bd) && !bd->IsRoleAA() && !bd->IsRoleArty();
}
static void BarbHeavyCount(CCircuitAI* circuit, CCircuitDef* bd)
{
	++barbHeaviesOrdered[circuit];
	fprintf(stderr, "[HEAVY LOG] ai=%d frame=%d heavy=%s n=%d\n", circuit->GetSkirmishAIId(), circuit->GetLastFrame(),
			bd->GetDef()->GetName(), barbHeaviesOrdered[circuit]);  // test-only - REMOVE BEFORE UPSTREAM
}
static void BarbScoutCount(CCircuitAI* circuit, CCircuitDef* bd)
{
	if (BarbScoutQuotaOn(circuit) && BarbIsScout(bd)) {
		++barbScoutsOrdered[circuit];
		fprintf(stderr, "[SCOUT LOG] ai=%d frame=%d scout=%s n=%d quota=%d\n", circuit->GetSkirmishAIId(), circuit->GetLastFrame(),
				bd->GetDef()->GetName(), barbScoutsOrdered[circuit], BarbScoutQuota(circuit));  // test-only - REMOVE BEFORE UPSTREAM
	}
}

//#define FACTORY_CHOICE 1
#ifdef FACTORY_CHOICE
static int tierDbg;
static std::string unitTypeDbg;
#endif

CFactoryManager::CFactoryManager(CCircuitAI* circuit)
		: ITaskModule(circuit, new CFactoryScript(circuit->GetScriptManager(), this))
		, metalRequire(0.f)
		, energyRequire(0.f)
		, isAssistRequired(false)
		, isSwitchTime(false)
		, lastSwitchFrame(-1)
		, noT1FacCount(0)
		, bpRatio(1.f)
		, reWeight(.5f)
{
	circuit->GetScheduler()->RunOnInit(CScheduler::GameJob(&CFactoryManager::Init, this));


	for (CCircuitDef& cdef : circuit->GetCircuitDefs()) {
		// Auto-assign roles
		auto setRoles = [circuit, &cdef](CCircuitDef::RoleT type) {
			if (circuit->GetBindedRole(cdef.GetMainRole()) != type) {
				cdef.SetMainRole(type);
				cdef.AddEnemyRole(type);
				cdef.AddRole(type);
			}
		};
		if (cdef.IsAbleToFly()) {
			setRoles(ROLE_TYPE(AIR));
		} else if (!cdef.IsMobile() && cdef.IsAttacker() && cdef.HasSurfToLand()) {
			setRoles(ROLE_TYPE(STATIC));
		} else if (cdef.GetDef()->IsBuilder() && cdef.IsBuilder() && !cdef.IsRoleComm()) {
			setRoles(ROLE_TYPE(BUILDER));
		}
		if (cdef.IsRoleComm()) {
			// NOTE: Omit AddRole to exclude commanders from response
//			cdef.SetMainRole(ROLE_TYPE(BUILDER));  // breaks retreat
			cdef.AddEnemyRole(ROLE_TYPE(COMM));
			cdef.AddEnemyRole(ROLE_TYPE(BUILDER));
		}
	}

	factoryData = circuit->GetAllyTeam()->GetFactoryData().get();
}

CFactoryManager::~CFactoryManager()
{
}

void CFactoryManager::InitHandlers()
{
	/*
	 * factory handlers
	 */
	auto factoryCreatedHandler = [this](CCircuitUnit* unit, CCircuitUnit* builder) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			nilTask->AssignTo(unit);
			this->circuit->AddActionUnit(unit);
		}

		CTerrainManager* terrainMgr = this->circuit->GetTerrainManager();
		terrainMgr->AddZoneOwn(unit->GetPos(this->circuit->GetLastFrame()));

		// Mark path from factory to lanePos as blocked
		if (unit->GetCircuitDef()->GetMobileId() >= 0) {  // no air factory
			CSetupManager* setupMgr = this->circuit->GetSetupManager();
			CCircuitDef* largestDef = GetLargestDef(unit->GetCircuitDef());
			if (largestDef == nullptr) {
				largestDef = setupMgr->GetCommChoice();
			}
			terrainMgr->AddBusPath(unit, setupMgr->GetLanePos(), largestDef);
		}
	};
	auto factoryFinishedHandler = [this](CCircuitUnit* unit) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			this->circuit->AddActionUnit(unit);
		}
		nilTask->RemoveAssignee(unit);
		idleTask->AssignTo(unit);

		TRY_UNIT(this->circuit, unit,
			unit->GetUnit()->SetRepeat(false);
			unit->GetUnit()->SetIdleMode(0);
		)

		this->circuit->GetEconomyManager()->AddFactoryInfo(unit);
		UnitAdded(unit, UseAs::FACTORY);

		lastSwitchFrame = this->circuit->GetLastFrame();
		EnableFactory(unit);
	};
	auto factoryIdleHandler = [](CCircuitUnit* unit) {
		unit->GetTask()->OnUnitIdle(unit);
	};
	auto factoryDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		IUnitTask* task = unit->GetTask();
		task->OnUnitDestroyed(unit, attacker);  // can change task
		unit->GetTask()->RemoveAssignee(unit);  // Remove unit from IdleTask

		// NOTE: Do not del if factory rotation wanted
		DelFactory(unit->GetCircuitDef());
		DisableFactory(unit);
		this->circuit->GetEconomyManager()->DelFactoryInfo(unit);

		CTerrainManager* terrainMgr = this->circuit->GetTerrainManager();
		terrainMgr->DelZoneOwn(unit->GetPos(this->circuit->GetLastFrame()));
		// Remove blocked path from factory to lanePos
		terrainMgr->DelBusPath(unit);

		UnitRemoved(unit, UseAs::FACTORY);
	};

	/*
	 * armnanotc handlers
	 */
	auto assistCreatedHandler = [this](CCircuitUnit* unit, CCircuitUnit* builder) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			nilTask->AssignTo(unit);
			this->circuit->AddActionUnit(unit);
		}
	};
	auto assistFinishedHandler = [this](CCircuitUnit* unit) {
		if (unit->GetTask() == nullptr) {
			unit->SetManager(this);
			this->circuit->AddActionUnit(unit);
		}
		nilTask->RemoveAssignee(unit);
		idleTask->AssignTo(unit);

		int frame = this->circuit->GetLastFrame();
		const AIFloat3& assPos = unit->GetPos(frame);
		TRY_UNIT(this->circuit, unit,
			unit->CmdPriority(0);
			// FIXME: BA
			if (unit->GetCircuitDef()->IsRoleSupport()) {
				unit->CmdBARPriority(0);
			}
			// FIXME: BA
		)

		// check factory nano belongs to
		const float radius = unit->GetCircuitDef()->GetBuildDistance() * 0.9f;
		const float sqRadius = SQUARE(radius);
		SAssistToFactory& af = assists[unit];
		for (SFactory& fac : factories) {
			if (assPos.SqDistance2D(fac.unit->GetPos(frame)) >= sqRadius) {
				continue;
			}
			auto it = fac.nanos.find(unit->GetCircuitDef());
			if (it == fac.nanos.end()) {
				fac.nanos[unit->GetCircuitDef()].incomeMod = unit->GetCircuitDef()->GetWorkerTime() / fac.unit->GetCircuitDef()->GetWorkerTime();
			}
			SAssistant& assist = fac.nanos[unit->GetCircuitDef()];
			const float metalUse = fac.miRequire * assist.incomeMod;
			const float energyUse = fac.eiRequire * assist.incomeMod + unit->GetCircuitDef()->GetUpkeepE();
			af.metalRequire = std::max(af.metalRequire, metalUse);
			af.energyRequire = std::max(af.energyRequire, energyUse);
			fac.miRequireTotal += metalUse;
			fac.eiRequireTotal += energyUse;
			assist.units.insert(unit);
			++fac.nanoSize;
			af.factories.insert(fac.unit);
		}
		if (!af.factories.empty()) {
			metalRequire += af.metalRequire;
			energyRequire += af.energyRequire;

			bool isInHaven = false;
			for (const AIFloat3& hav : havens) {
				if (assPos.SqDistance2D(hav) < sqRadius) {
					isInHaven = true;
					break;
				}
			}
			if (!isInHaven) {
				havens.push_back(assPos);
			}
		}

		UnitAdded(unit, UseAs::ASSIST);
	};
	auto assistIdleHandler = [](CCircuitUnit* unit) {
		unit->GetTask()->OnUnitIdle(unit);
	};
	auto assistDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		IUnitTask* task = unit->GetTask();
		task->OnUnitDestroyed(unit, attacker);  // can change task
		unit->GetTask()->RemoveAssignee(unit);  // Remove unit from IdleTask

		if (task->GetType() == IUnitTask::Type::NIL) {
			return;
		}
		const AIFloat3& assPos = unit->GetPos(this->circuit->GetLastFrame());
		const float radius = unit->GetCircuitDef()->GetBuildDistance();
		const float sqRadius = SQUARE(radius);
		for (SFactory& fac : factories) {
			auto fit = fac.nanos.find(unit->GetCircuitDef());
			if (fit == fac.nanos.end()) {
				continue;
			}
			SAssistant& assist = fit->second;
			if (assist.units.erase(unit) == 0) {
				continue;
			}
			const float metalUse = fac.miRequire * assist.incomeMod;
			const float energyUse = fac.eiRequire * assist.incomeMod + unit->GetCircuitDef()->GetUpkeepE();
			fac.miRequireTotal -= metalUse;
			fac.eiRequireTotal -= energyUse;
			if (--fac.nanoSize > 0) {
				continue;
			}
			auto it = havens.begin();
			while (it != havens.end()) {
				if (it->SqDistance2D(assPos) < sqRadius) {
					*it = havens.back();
					havens.pop_back();
				} else {
					++it;
				}
			}
		}
		SAssistToFactory& af = assists[unit];
		if (!af.factories.empty()) {
			metalRequire -= af.metalRequire;
			energyRequire -= af.energyRequire;
		}
		assists.erase(unit);

		UnitRemoved(unit, UseAs::ASSIST);
	};

	ReadConfig();

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	for (CCircuitDef& cdef : circuit->GetCircuitDefs()) {
		if (cdef.IsMobile() || !cdef.GetDef()->IsBuilder()) {
			continue;
		}

		CCircuitDef::Id unitDefId = cdef.GetId();
		// FIXME: Caretaker can be factory. Make attributes?
		if (cdef.IsBuilder() && (factoryDefs.find(unitDefId) != factoryDefs.end())) {
			createdHandler[unitDefId] = factoryCreatedHandler;
			finishedHandler[unitDefId] = factoryFinishedHandler;
			idleHandler[unitDefId] = factoryIdleHandler;
			destroyedHandler[unitDefId] = factoryDestroyedHandler;
			economyMgr->AddFactoryDef(&cdef);
		} else if (cdef.IsAbleToAssist()
			&& (std::max(cdef.GetDef()->GetXSize(), cdef.GetDef()->GetZSize()) * SQUARE_SIZE < cdef.GetBuildDistance()))
		{
			createdHandler[unitDefId] = assistCreatedHandler;
			finishedHandler[unitDefId] = assistFinishedHandler;
			idleHandler[unitDefId] = assistIdleHandler;
			destroyedHandler[unitDefId] = assistDestroyedHandler;
			economyMgr->AddAssistDef(&cdef);
		}
	}
}

void CFactoryManager::ReadConfig()
{
	const Json::Value& root = circuit->GetSetupManager()->GetConfig();
	const std::string& cfgName = circuit->GetSetupManager()->GetConfigName();

	CMaskHandler& sideMasker = circuit->GetGameAttribute()->GetSideMasker();
	sideInfos.resize(sideMasker.GetMasks().size());

	const Json::Value& econom = root["economy"];
	const Json::Value& nanotc = econom["assist"];
	for (const auto& kv : sideMasker.GetMasks()) {
		SSideInfo& sideInfo = sideInfos[kv.second.type];

		const std::string& nanoName = nanotc.get(kv.first, "").asString();
		CCircuitDef* assistDef = circuit->GetCircuitDef(nanoName.c_str());
		if (assistDef == nullptr) {
			assistDef = circuit->GetEconomyManager()->GetSideInfo().defaultDef;
			circuit->LOG("CONFIG %s: has unknown assistDef '%s'", cfgName.c_str(), nanoName.c_str());
		}
		sideInfo.assistDef = assistDef;
	}

	const Json::Value& product = econom["production"];
	newFacModM = product.get((unsigned)0, 0.8f).asFloat();
	newFacModE = product.get((unsigned)1, 0.8f).asFloat();
	facModM = product.get((unsigned)2, 0.8f).asFloat();
	facModE = product.get((unsigned)3, 0.8f).asFloat();

	numBatch = root["quota"].get("num_batch", 5).asInt();

	/*
	 * Roles, attributes and retreat
	 */
	std::map<CCircuitDef::RoleT, std::set<CCircuitDef::Id>> roleDefs;
	CCircuitDef::RoleName& roleNames = CCircuitDef::GetRoleNames();
	CCircuitDef::AttrName& attrNames = CCircuitDef::GetAttrNames();
	std::set<CCircuitDef::RoleT> modRoles;
	const Json::Value& behaviours = root["behaviour"];
	for (const std::string& defName : behaviours.getMemberNames()) {
		CCircuitDef* cdef = circuit->GetCircuitDef(defName.c_str());
		if (cdef == nullptr) {
			circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), defName.c_str());
			continue;
		}

		// Read roles from config
		const Json::Value& behaviour = behaviours[defName];
		const Json::Value& role = behaviour["role"];
		if (role.empty()) {
			circuit->LOG("CONFIG %s: '%s' has no role", cfgName.c_str(), defName.c_str());
			continue;
		}

		const std::string& mainName = role[0].asString();
		auto it = roleNames.find(mainName);
		if (it == roleNames.end()) {
			circuit->LOG("CONFIG %s: %s has unknown main role '%s'", cfgName.c_str(), defName.c_str(), mainName.c_str());
			continue;
		}
		cdef->SetMainRole(it->second.type);
		cdef->AddRole(it->second.type, circuit->GetBindedRole(it->second.type));
		roleDefs[it->second.type].insert(cdef->GetId());

//		if (role.size() < 2) {
			cdef->AddEnemyRoles(it->second.mask);
//		} else {
			for (unsigned i = 1; i < role.size(); ++i) {
				const std::string& enemyName = role[i].asString();
				it = roleNames.find(enemyName);
				if (it == roleNames.end()) {
					circuit->LOG("CONFIG %s: %s has unknown enemy role '%s'", cfgName.c_str(), defName.c_str(), enemyName.c_str());
					continue;
				}
				cdef->AddEnemyRoles(it->second.mask);
//				cdef->AddRole(it->second.type, circuit->GetBindedRole(it->second.type));
			}
//		}

		// Read optional roles and attributes
		const Json::Value& attributes = behaviour["attribute"];
		for (const Json::Value& attr : attributes) {
			const std::string& attrName = attr.asString();
			it = roleNames.find(attrName);
			if (it == roleNames.end()) {
				auto it = attrNames.find(attrName);
				if (it == attrNames.end()) {
					circuit->LOG("CONFIG %s: %s has unknown attribute '%s'", cfgName.c_str(), defName.c_str(), attrName.c_str());
					continue;
				} else {
					cdef->AddAttribute(it->second.type);
				}
			} else {
				cdef->AddRole(it->second.type, circuit->GetBindedRole(it->second.type));
				roleDefs[it->second.type].insert(cdef->GetId());
			}
		}
		if (cdef->IsAttrNoDGun()) {
			cdef->RemDGun();
		}

		const Json::Value& fire = behaviour["fire_state"];
		if (!fire.isNull()) {
			cdef->SetFireState(fire.asInt());
		}

		const Json::Value& move = behaviour["move_state"];
		if (!move.isNull()) {
			cdef->SetMoveState(move.asInt());
		}

		const Json::Value& slowOnOff = behaviour["slow_target"];
		if (!slowOnOff.isNull()) {
			cdef->AddAttribute(ATTR_TYPE(ONOFF));
			cdef->SetOnSlow(slowOnOff.asBool());
		}
		cdef->SetOn(behaviour.get("on", true).asBool());

		const Json::Value& reload = behaviour["reload"];
		if (!reload.isNull()) {
			cdef->SetReloadTime(reload.asFloat() * FRAMES_PER_SEC);
		}

		const Json::Value& limit = behaviour["limit"];
		if (!limit.isNull()) {
			cdef->SetMaxThisUnit(std::min(limit.asInt(), cdef->GetMaxThisUnit()));
		}

		const Json::Value& since = behaviour["since"];
		if (!since.isNull()) {
			cdef->SetSinceFrame(since.asInt() * FRAMES_PER_SEC);
		}

		const Json::Value& coold = behaviour["cooldown"];
		if (!coold.isNull()) {
			cdef->SetCooldown(coold.asInt() * FRAMES_PER_SEC);
		}

		cdef->SetGoalBuildMod(behaviour.get("build_mod", cdef->GetGoalBuildMod()).asFloat());

		const Json::Value& retreat = behaviour.get("retreat", cdef->GetRetreat());
		if (retreat.isNumeric()) {
			cdef->SetRetreat(retreat.asFloat());
		} else {
			const float min = retreat.get((unsigned)0, cdef->GetRetreat()).asFloat();
			const float max = retreat.get((unsigned)1, cdef->GetRetreat()).asFloat();
			cdef->SetRetreat((float)rand() / RAND_MAX * (max - min) + min);
		}

		const Json::Value& selfDHP = behaviour["selfd_hp"];
		if (!selfDHP.isNull()) {
			cdef->SetSelfDHP(selfDHP.asFloat());
		}

		const Json::Value& pwrMod = behaviour["power"];
		if (!pwrMod.isNull()) {
			cdef->ModPower(pwrMod.asFloat());
		}
		const Json::Value& thrMod = behaviour["threat"];
		if (!thrMod.isNull()) {
			if (thrMod.isNumeric()) {
				const float mod = thrMod.asFloat();
				cdef->ModDefThreat(mod);
				cdef->ModAirThreat(mod);
				cdef->ModSurfThreat(mod);
				cdef->ModWaterThreat(mod);
			} else if (thrMod.isObject()) {
				cdef->ModAirThreat(thrMod.get("air", 1.f).asFloat());
				cdef->ModSurfThreat(thrMod.get("surf", 1.f).asFloat());
				cdef->ModWaterThreat(thrMod.get("water", 1.f).asFloat());
				const float defMod = thrMod.get("default", 1.f).asFloat();
				cdef->ModDefThreat(defMod);
				const Json::Value& thrRole = thrMod["vs"];
				if (!thrRole.isNull()) {
					for (auto& kv : roleNames) {
						const float rolMod = thrRole.get(kv.first, defMod).asFloat();
						if (rolMod != defMod) {
							modRoles.insert(kv.second.type);
						}
						cdef->ModThreatMod(kv.second.type, rolMod);
					}
				}
			}
		}

		const Json::Value& range = behaviour["range"];
		if (!range.isNull()) {
			if (range.isNumeric()) {
				cdef->SetRange(range.asFloat());
			} else if (range.isArray()) {
				cdef->SetRange(CCircuitDef::RangeType::AIR, range.get((unsigned)0, cdef->GetMaxRange(CCircuitDef::RangeType::AIR)).asFloat());
				cdef->SetRange(CCircuitDef::RangeType::LAND, range.get((unsigned)1, cdef->GetMaxRange(CCircuitDef::RangeType::LAND)).asFloat());
				cdef->SetRange(CCircuitDef::RangeType::WATER, range.get((unsigned)2, cdef->GetMaxRange(CCircuitDef::RangeType::WATER)).asFloat());
			} else if (range.isObject()) {
				cdef->SetRange(CCircuitDef::RangeType::AIR, range.get("air", cdef->GetMaxRange(CCircuitDef::RangeType::AIR)).asFloat());
				cdef->SetRange(CCircuitDef::RangeType::LAND, range.get("surf", cdef->GetMaxRange(CCircuitDef::RangeType::LAND)).asFloat());
				cdef->SetRange(CCircuitDef::RangeType::WATER, range.get("water", cdef->GetMaxRange(CCircuitDef::RangeType::WATER)).asFloat());
			}
		}

		cdef->SetIgnore(behaviour.get("ignore", cdef->IsIgnore()).asBool());

		const Json::Value& mpOffset = behaviour["midposoffset"];
		if (!mpOffset.isNull()) {
			float x = mpOffset.get((unsigned)0, 0.f).asFloat();
			float y = mpOffset.get((unsigned)1, 0.f).asFloat();
			float z = mpOffset.get((unsigned)2, 0.f).asFloat();
			cdef->SetMidPosOffset(x, y, z);
		}

		const Json::Value& buildSpeed = behaviour["build_speed"];
		if (!buildSpeed.isNull()) {
			cdef->SetBuildSpeed(buildSpeed.asFloat());
		}
	}
	circuit->GetAllyTeam()->NonDefaultThreats(std::move(modRoles), circuit);

	/*
	 * Factories
	 */
	const bool warnProb = root.get("warn_probability", true).asBool();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const Json::Value& factories = root["factory"];
	float minSpeed = std::numeric_limits<float>::max();
	float maxSpeed = 0.f;
	for (const std::string& fac : factories.getMemberNames()) {
		CCircuitDef* cdef = circuit->GetCircuitDef(fac.c_str());
		if (cdef == nullptr) {
			circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), fac.c_str());
			continue;
		}
		SImmobileType::Id itId = cdef->GetImmobileId();
		if (itId < 0) {  // didn't identify proper type?
			circuit->LOG("CONFIG %s: '%s' has unknown immobile type", cfgName.c_str(), fac.c_str());
			continue;
		}

		const Json::Value& factory = factories[fac];
		SFactoryDef facDef;

		// TODO: Replace importance with proper terrain analysis (size, hardness, unit's power, speed)
		const Json::Value& importance = factory["importance"];
		if (importance.isNull()) {
			facDef.startImp = 1.0f;
			facDef.switchImp = 1.0f;
		} else {
			facDef.startImp = importance.get((unsigned)0, 1.0f).asFloat();
			facDef.switchImp = importance.get((unsigned)1, 1.0f).asFloat();
			// FIXME: DEBUG Silly t1 detection
			facDef.isT1 = (facDef.switchImp <= .0f);
			// FIXME: DEBUG
		}

		facDef.isRequireEnergy = factory.get("require_energy", false).asBool();

		const Json::Value& items = factory["unit"];
		const Json::Value& tiers = factory["income_tier"];
		facDef.buildDefs.reserve(items.size());
		const unsigned tierSize = tiers.size();
		facDef.incomes.reserve(tierSize + 1);

		CCircuitDef* landDef = nullptr;
		CCircuitDef* waterDef = nullptr;
		float landSize = std::numeric_limits<float>::max();
		float waterSize = std::numeric_limits<float>::max();
		std::vector<unsigned> trueIndex;
		unsigned itemsAmount = 0;
		float avgSpeed = 0.f;

		for (unsigned i = 0; i < items.size(); ++i) {
			CCircuitDef* udef = circuit->GetCircuitDef(items[i].asCString());
			if (udef == nullptr) {
				circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), items[i].asCString());
				continue;
			}
			if (!cdef->CanBuild(udef)) {  // buildlist from modoptions
				circuit->LOG("CONFIG %s: factory '%s' can't build '%s'", cfgName.c_str(), fac.c_str(), items[i].asCString());
				continue;
			}
			trueIndex.push_back(i);
			facDef.buildDefs.push_back(udef);

			// identify surface representatives
			if (udef->GetMobileId() < 0) {
				if (landDef == nullptr) {
					landDef = udef;
				}
				if (waterDef == nullptr) {
					waterDef = udef;
				}
				continue;
			}
			SArea* area = terrainMgr->GetMobileTypeById(udef->GetMobileId())->areaLargest;
			if (area == nullptr) {
				continue;
			}
			if ((area->mobileType->maxElevation > 0.f) && (landSize > area->percentOfMap)) {
				landSize = area->percentOfMap;
				landDef = udef;
			}
			if (((area->mobileType->minElevation < 0.f) || udef->IsFloater()) && (waterSize > area->percentOfMap)) {
				waterSize = area->percentOfMap;
				waterDef = udef;
			}

			avgSpeed += udef->GetSpeed();
			++itemsAmount;
		}
		if (facDef.buildDefs.empty()) {
			continue;  // ignore empty factory
		}
		facDef.landDef = landDef;
		facDef.waterDef = waterDef;

		if (itemsAmount > 0) {
			avgSpeed /= itemsAmount;
		}
		minSpeed = std::min(minSpeed, avgSpeed);
		maxSpeed = std::max(maxSpeed, avgSpeed);
		facDef.mapSpeedPerc = avgSpeed;

		auto fillProbs = [this, &cfgName, &facDef, &fac, &factory, &trueIndex, warnProb](unsigned i, const char* type, SFactoryDef::Tiers& tiers) {
			const Json::Value& tierType = factory[type];
			if (tierType.isNull()) {
				return false;
			}
			const Json::Value& tier = tierType[utils::int_to_string(i, "tier%i")];
			if (tier.isNull()) {
				return false;
			}
			std::vector<float>& probs = tiers[i];
			probs.reserve(facDef.buildDefs.size());
			float sum = .0f;
			for (unsigned j : trueIndex) {
				const float p = tier[j].asFloat();
				sum += p;
				probs.push_back(p);
			}
			if (warnProb && (std::fabs(sum - 1.0f) > 0.0001f)) {
				circuit->LOG("CONFIG %s: %s's %s_tier%i total probability = %f", cfgName.c_str(), fac.c_str(), type, i, sum);
			}
			return true;
		};
		unsigned i = 0;
		for (; i < tierSize; ++i) {
			facDef.incomes.push_back(tiers[i].asFloat());
			fillProbs(i, "air", facDef.airTiers);
			fillProbs(i, "land", facDef.landTiers);
			fillProbs(i, "water", facDef.waterTiers);
		}
		fillProbs(i, "air", facDef.airTiers);
		fillProbs(i, "land", facDef.landTiers);
		fillProbs(i, "water", facDef.waterTiers);

//		if (facDef.incomes.empty()) {
			facDef.incomes.push_back(std::numeric_limits<float>::max());
//		}
		if (facDef.landTiers.empty()) {
			if (!facDef.airTiers.empty()) {
				facDef.landTiers = facDef.airTiers;
			} else if (!facDef.waterTiers.empty()) {
				facDef.landTiers = facDef.waterTiers;
			} else {
				facDef.landTiers[0];  // create empty tier
			}
		}
		if (facDef.waterTiers.empty()) {
			facDef.waterTiers = facDef.landTiers;
		}
		if (facDef.airTiers.empty()) {
			facDef.airTiers = terrainMgr->IsWaterMap() ? facDef.waterTiers : facDef.landTiers;
		}

		facDef.nanoCount = factory.get("caretaker", 1).asUInt();

		factoryDefs[cdef->GetId()] = facDef;
	}

	const Json::Value& select = root["select"];
	const Json::Value& offset = select["offset"];
	const Json::Value& speed = select["speed"];
	const Json::Value& map = select["map"];
	airMapPerc = select.get("air_map", 80.0f).asFloat();
	minOffset = offset.get((unsigned)0, -20.0f).asFloat();
	const float maxOffset = offset.get((unsigned)1, 20.0f).asFloat();
	lenOffset = maxOffset - minOffset;
	const float minSpPerc = speed.get((unsigned)0, 0.0f).asFloat();
	const float maxSpPerc = speed.get((unsigned)1, 40.0f).asFloat();
	const float minMap = map.get((unsigned)0, 8.0f).asFloat();
	const float maxMap = map.get((unsigned)1, 24.0f).asFloat();
	const float minMapSp = SQUARE(minMap) * minSpeed;
	const float mapSize = (circuit->GetMap()->GetWidth() / 64) * (circuit->GetMap()->GetHeight() / 64);
	const float speedFactor = (maxSpPerc - minSpPerc) / (SQUARE(maxMap) * maxSpeed - minMapSp);
	for (auto& kv : factoryDefs) {
		float avgSpeed = kv.second.mapSpeedPerc;
		kv.second.mapSpeedPerc = speedFactor * (mapSize * avgSpeed - minMapSp) + minSpPerc;
	}

	noAirNum = select.get("no_air", 2).asUInt();

	bpRatio = root["economy"].get("buildpower", 1.f).asFloat();
	reWeight = root["response"].get("_weight_", .5f).asFloat();
}

void CFactoryManager::Init()
{
	CSetupManager::StartFunc subinit = [this](const AIFloat3& pos) {
		CScheduler* scheduler = circuit->GetScheduler().get();
		const int interval = 4;
		const int offset = circuit->GetSkirmishAIId() % interval;
		scheduler->RunJobEvery(CScheduler::GameJob(&CFactoryManager::UpdateIdle, this), interval, offset + 0);
		scheduler->RunJobEvery(CScheduler::GameJob(&CFactoryManager::Update, this), interval, offset + 2);

		scheduler->RunJobEvery(CScheduler::GameJob(&CFactoryManager::Watchdog, this),
								FRAMES_PER_SEC * 60,
								circuit->GetSkirmishAIId() * WATCHDOG_COUNT + 11);
	};

	circuit->GetSetupManager()->ExecOnFindStart(subinit);
}

int CFactoryManager::UnitCreated(CCircuitUnit* unit, CCircuitUnit* builder)
{
	CCircuitDef* cdef = unit->GetCircuitDef();
	// FIXME: Why is it here and not in top level, before module call?
	TRY_UNIT(circuit, unit,
		unit->CmdSetFireState(cdef->GetFireState());
		unit->CmdSetMoveState(cdef->GetMoveState());
	)

	auto search = createdHandler.find(cdef->GetId());
	if (search != createdHandler.end()) {
		search->second(unit, builder);
	}

	if (unit->GetTask() == nullptr) {  // all units without handlers
		unit->SetManager(this);
		nilTask->AssignTo(unit);
		circuit->AddActionUnit(unit);
	}

	if (builder == nullptr) {
		return 0; //signaling: OK
	}

	IUnitTask* task = builder->GetTask();
	if ((task == nullptr) || (task->GetType() != IUnitTask::Type::FACTORY)) {
		return 0; //signaling: OK
	}

	if (unit->GetUnit()->IsBeingBuilt()) {
		CRecruitTask* taskR = static_cast<CRecruitTask*>(task);
		if (taskR->GetTarget() == nullptr) {
			taskR->SetTarget(unit);
			unfinishedUnits[unit] = taskR;
		}
	}

	return 0; //signaling: OK
}

int CFactoryManager::UnitFinished(CCircuitUnit* unit)
{
	auto iter = unfinishedUnits.find(unit);
	if (iter != unfinishedUnits.end()) {
		DoneTask(iter->second);
	}
	auto itre = repairUnits.find(unit->GetId());
	if (itre != repairUnits.end()) {
		DoneTask(itre->second);
	}

	auto search = finishedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != finishedHandler.end()) {
		search->second(unit);
	}

	return 0; //signaling: OK
}

int CFactoryManager::UnitIdle(CCircuitUnit* unit)
{
	auto search = idleHandler.find(unit->GetCircuitDef()->GetId());
	if (search != idleHandler.end()) {
		search->second(unit);
	}

	return 0; //signaling: OK
}

int CFactoryManager::UnitDestroyed(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	auto iter = unfinishedUnits.find(unit);
	if (iter != unfinishedUnits.end()) {
		AbortTask(iter->second);
	}
	auto itre = repairUnits.find(unit->GetId());
	if (itre != repairUnits.end()) {
		AbortTask(itre->second);
	}

	auto search = destroyedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != destroyedHandler.end()) {
		search->second(unit, attacker);
	}

	return 0; //signaling: OK
}

CRecruitTask* CFactoryManager::Enqueue(const TaskS::SRecruitTask& ti)
{
	CRecruitTask* task = new CRecruitTask(this, ti.priority, ti.buildDef, ti.position, ti.type, ti.radius);
	factoryTasks.push_back(task);
	updateTasks.push_back(task);
	TaskAdded(task);
	return task;
}

IUnitTask* CFactoryManager::Enqueue(const TaskS::SServSTask& ti)
{
	IUnitTask* task;

	switch (ti.type) {
		case IBuilderTask::BuildType::REPAIR: {
			auto it = repairUnits.find(ti.target->GetId());
			if (it != repairUnits.end()) {
				return it->second;
			}
			task = new CSRepairTask(this, ti.priority, ti.target);
		} break;
		case IBuilderTask::BuildType::RECLAIM: {
			task = new CSReclaimTask(this, ti.priority, ti.position, {0.f, 0.f}, ti.timeout, ti.radius);
		} break;
		case IBuilderTask::BuildType::PATROL: {
			task = new CSPatrolTask(this, ti.priority, ti.position, ti.timeout);
		} break;
		default:
		case IBuilderTask::BuildType::WAIT: {
			task = new CSWaitTask(this, ti.stop, ti.timeout);
		} break;
	}

	updateTasks.push_back(task);
	TaskAdded(task);
	return task;
}

void CFactoryManager::DequeueTask(IUnitTask* task, bool done)
{
	switch (task->GetType()) {
		case IUnitTask::Type::FACTORY:{
			switch (static_cast<IBuilderTask*>(task)->GetBuildType()) {
				case IBuilderTask::BuildType::RECRUIT: {
					auto it = std::find(factoryTasks.begin(), factoryTasks.end(), task);
					if (it != factoryTasks.end()) {
						factoryTasks.erase(it);
					}
					unfinishedUnits.erase(static_cast<CRecruitTask*>(task)->GetTarget());
				} break;
				case IBuilderTask::BuildType::REPAIR: {
					repairUnits.erase(static_cast<CSRepairTask*>(task)->GetTargetId());
				} break;
				default: break;  // RECLAIM
			}
		} break;
		default: break;
	}  // WAIT
	ITaskModule::DequeueTask(task, done);
}

void CFactoryManager::ApplySwitchFrame()
{
	lastSwitchFrame = circuit->GetLastFrame();
	isSwitchTime = false;
}

bool CFactoryManager::IsSwitchTime()
{
	if (!isSwitchTime) {
		isSwitchTime = static_cast<CFactoryScript*>(script)->IsSwitchTime(lastSwitchFrame);
	}
	const int frame = circuit->GetLastFrame();
	if (!isSwitchTime && (frame >= FRAMES_PER_SEC * 300) && !factories.empty()
		&& !BarbOff(circuit, "BARB_NO_TECH_EARLY"))  // [TECH EARLY] first T2 lab when safe and affordable
	{
		bool allT1 = true;
		for (const SFactory& fac : factories) {
			if (!IsT1Factory(fac.unit->GetCircuitDef())) {
				allT1 = false;
				break;
			}
		}
		if (allT1) {
			CEconomyManager* ecoMgr = circuit->GetEconomyManager();
			const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(circuit);
			const bool isSafe = !hs.rebuild && ((hs.threat < 150.f) || (hs.threat < 0.5f * hs.army));
			const float mInc = ecoMgr->GetAvgMetalIncome();
			const float eInc = ecoMgr->GetAvgEnergyIncome();
			if (isSafe && (mInc >= 15.f) && (eInc >= 250.f)) {
				isSwitchTime = true;
				circuit->LOG("[TECH LOG] ai=%d time=%d:%02d early T2 switch: mIncome=%.1f eIncome=%.0f mCur=%.0f threat=%.0f army=%.0f",
						circuit->GetSkirmishAIId(), frame / (FRAMES_PER_SEC * 60), (frame / FRAMES_PER_SEC) % 60,
						mInc, eInc, ecoMgr->GetMetalCur(), hs.threat, hs.army);  // test-only
			}
		}
	}
	return isSwitchTime;
}

bool CFactoryManager::IsSwitchAllowed(CCircuitDef* facDef) const
{
	return static_cast<CFactoryScript*>(script)->IsSwitchAllowed(facDef);
}

CCircuitUnit* CFactoryManager::NeedUpgrade(unsigned int nanoQueued)
{
	const int frame = circuit->GetLastFrame();
	unsigned facSize = factories.size();
	CEconomyManager* ecoMgr = circuit->GetEconomyManager();
	const float capMul = ((circuit->GetLastFrame() > FRAMES_PER_SEC * 300) && (ecoMgr->GetMetalCur() > ecoMgr->GetMetalStore() * 0.5f) && (ecoMgr->GetMetalCur() > 600.f) && (!BarbOff(circuit, "BARB_NO_BP_SURPLUS"))) ? 2.f : 1.f;  // [BP SURPLUS]
	const bool isBpShort = BarbBpShort(circuit, nanoQueued);  // [BP TARGET] cap lifted while below the income-based target
	for (auto itF = factories.rbegin(); itF != factories.rend(); ++itF) {
		SFactory& fac = *itF;

		auto itD = factoryDefs.find(fac.unit->GetCircuitDef()->GetId());
		if (itD != factoryDefs.end()) {
			const SFactoryDef& facDef = itD->second;

			for (CCircuitDef* cdef : facDef.buildDefs) {
				if (cdef->IsAvailable(frame)) {
					if ((fac.nanoSize + nanoQueued < facSize * fac.weight * capMul) || isBpShort) {  // [BP SURPLUS] was facSize * fac.weight
						return fac.unit;
					} else {
						break;
					}
				}
			}
		}
	}
	return nullptr;
}

CCircuitUnit* CFactoryManager::GetClosestFactory(const AIFloat3& position)
{
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
//	CTerrainManager::CorrectPosition(position);
	const int iS = terrainMgr->GetSectorIndex(position);
	CCircuitUnit* factory = nullptr;
	float minSqDist = std::numeric_limits<float>::max();
	const int frame = circuit->GetLastFrame();
	for (SFactory& fac : factories) {
		if (IsT1Factory(fac.unit->GetCircuitDef())) {
			continue;
		}
		SArea* area = fac.unit->GetArea();
		if ((area != nullptr) && (area->sector.find(iS) == area->sector.end())) {
			continue;
		}
		const AIFloat3& facPos = fac.unit->GetPos(frame);
		float sqDist = position.SqDistance2D(facPos);
		if (minSqDist > sqDist) {
			minSqDist = sqDist;
			factory = fac.unit;
		}
	}
	// FIXME: DEBUG lazy t1 factory check
	if (factory == nullptr) {
		for (SFactory& fac : factories) {
			if (!IsT1Factory(fac.unit->GetCircuitDef())) {
				continue;
			}
			SArea* area = fac.unit->GetArea();
			if ((area != nullptr) && (area->sector.find(iS) == area->sector.end())) {
				continue;
			}
			const AIFloat3& facPos = fac.unit->GetPos(frame);
			float sqDist = position.SqDistance2D(facPos);
			if (minSqDist > sqDist) {
				minSqDist = sqDist;
				factory = fac.unit;
			}
		}
	}
	// FIXME: DEBUG
	return factory;
}

//CCircuitDef* CFactoryManager::GetClosestDef(AIFloat3& position, CCircuitDef::RoleT role)
//{
//	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
//	CTerrainManager::CorrectPosition(position);
//	int iS = terrainMgr->GetSectorIndex(position);
//	CCircuitDef* roleDef = nullptr;
//	float minSqDist = std::numeric_limits<float>::max();
//	const int frame = circuit->GetLastFrame();
//	for (SFactory& fac : factories) {
//		STerrainMapArea* area = fac.unit->GetArea();
//		if ((area != nullptr) && (area->sector.find(iS) == area->sector.end())) {
//			continue;
//		}
//		const AIFloat3& facPos = fac.unit->GetPos(frame);
//		float sqDist = position.SqDistance2D(facPos);
//		if (minSqDist < sqDist) {
//			continue;
//		}
//		const SFactoryDef& facDef = factoryDefs.find(fac.unit->GetCircuitDef()->GetId())->second;
//		CCircuitDef* cdef = GetFacRoleDef(role, facDef);
//		if (cdef != nullptr) {
//			roleDef = cdef;
//			minSqDist = sqDist;
//			position = facPos;
//		}
//	}
//	return roleDef;
//}

AIFloat3 CFactoryManager::GetClosestHaven(CCircuitUnit* unit) const
{
	if (havens.empty()) {
		return -RgtVector;
	}
	float metric = std::numeric_limits<float>::max();
	const AIFloat3& position = unit->GetPos(circuit->GetLastFrame());
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	auto it = havens.begin(), havIt = havens.end();
	for (; it != havens.end(); ++it) {
		if (!terrainMgr->CanMoveToPos(unit->GetArea(), *it)) {
			continue;
		}
		float qdist = it->SqDistance2D(position);
		if (qdist < metric) {
			havIt = it;
			metric = qdist;
		}
	}
	return (havIt != havens.end()) ? *havIt : AIFloat3(-RgtVector);
}

AIFloat3 CFactoryManager::GetClosestHaven(const AIFloat3& position) const
{
	if (havens.empty()) {
		return -RgtVector;
	}
	float metric = std::numeric_limits<float>::max();
	auto it = havens.begin(), havIt = havens.end();
	for (; it != havens.end(); ++it) {
		float qdist = it->SqDistance2D(position);
		if (qdist < metric) {
			havIt = it;
			metric = qdist;
		}
	}
	return (havIt != havens.end()) ? *havIt : AIFloat3(-RgtVector);
}

const CFactoryManager::SSideInfo& CFactoryManager::GetSideInfo() const
{
	return sideInfos[circuit->GetSideId()];
}

// batch18p [OPENING] threat check + Steady / Eco plans (see batch18p.py for the rules)
struct SBarbOpening {
	int plan = -1;       // -1 undecided, 0 default, 1 steady, 2 eco
	int phase = 0;       // 1 hold at 2 constructors, 2 mixing, 3 done
	int armyUnits = 0;   // combat units now (last check)
	int conMark = 0;     // combat units when the last forced constructor was made
	int forced = 0;
	int nextLog = 0;
	bool tentative = false;  // batch18p2 Steady because nothing is known yet; re-checked
	std::set<int> armySeen;  // batch18p3 every combat unit id seen (units built, not alive)

	int nextCheck = 0;
	float peakThreat = 0.f;  // batch18p4 strongest armed force seen near base in the last 2 min
	int peakFrame = 0;
};

static std::map<int, SBarbOpening> barbOpen;

static int barbOpenForce = 0;  // set while DefaultMakeTask asks UpdateBuildPower for a forced constructor

static float BarbOpenEnv(const char* k, float d)
{
	const char* v = getenv(k);
	return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : d;
}

// 1: make a constructor now, -1: hold constructors, 0: default rules
static int BarbOpeningWant(CCircuitAI* c, CCircuitUnit* fac)
{
	const bool barbOpenOn = BarbOff(c, "BARB_OPENING") || (getenv("BARB_OPENING_FORCE") != nullptr);  // batch18r opt-in
	if (!barbOpenOn || BarbOff(c, "BARB_NO_OPENING") || (fac->GetCircuitDef()->GetMobileId() < 0)) {

		return 0;  // off, or an air plant
	}
	SBarbOpening& s = barbOpen[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	const int ai = c->GetSkirmishAIId();
	const AIFloat3& basePos = c->GetSetupManager()->GetBasePos();
	if ((s.plan < 0) || (s.tentative && (frame >= s.nextCheck))) {  // batch18p2 re-check while tentative
		if ((s.plan < 0) && (frame < FRAMES_PER_SEC * (int)BarbOpenEnv("BARB_OPENING_DECIDE_SEC", 150.f))) {
			return 0;
		}
		const bool first = (s.plan < 0);
		s.nextCheck = frame + FRAMES_PER_SEC * 30;

		CCircuitDef* groundDef = nullptr;  // the commander walks like our ground units
		for (const auto& kv : c->GetTeamUnits()) {
			if (kv.second->GetCircuitDef()->IsRoleComm()) {
				groundDef = kv.second->GetCircuitDef();
				break;
			}
		}
		CTerrainManager* terrainMgr = c->GetTerrainManager();
		terrain::SArea* area = (groundDef != nullptr) ? terrainMgr->GetCurrentMapArea(groundDef, basePos).first : nullptr;
		const float areaPct = (area != nullptr) ? area->percentOfMap : 100.f;
		const float rivalR = BarbOpenEnv("BARB_OPENING_R", 2500.f);
		std::set<int> rivals;
		float pressure = 0.f;
		for (const auto& ekv : c->GetMapManager()->GetHostileUnits()) {
			const CEnemyUnit* e = ekv.second;
			if (e->IsHidden()) continue;
			const CCircuitDef* ed = e->GetCircuitDef();
			if ((ed != nullptr) && ed->IsAbleToFly()) continue;
			const AIFloat3& ep = e->GetPos();
			const float sq = ep.SqDistance2D(basePos);
			if (sq > SQUARE(rivalR)) continue;
			if ((area != nullptr) && !terrainMgr->CanMobileReachAt(area, ep, 0.f)) continue;  // across water: not an early threat
			rivals.insert(e->GetAllyTeam());
			if ((sq < SQUARE(1000.f)) && e->IsInRadarOrLOS() && ((ed == nullptr) || (ed->IsMobile() && ed->IsAttacker()))) {
				pressure += (ed != nullptr) ? std::max(e->GetCost(), 1.f) : 50.f;
			}
		}
		const bool congested = ((int)rivals.size() >= 2) || (pressure >= 150.f);
		const bool isolated = rivals.empty() && (areaPct < BarbOpenEnv("BARB_OPENING_ISLAND", 20.f));
		const bool confirmTime = frame >= FRAMES_PER_SEC * (int)BarbOpenEnv("BARB_OPENING_CONFIRM_SEC", 360.f);
		const int oldPlan = s.plan;
		const bool wasTentative = s.tentative;
		const char* cls;
		if (congested) {
			cls = "congested";
			s.plan = 1;
			s.tentative = false;
		} else if (isolated) {
			cls = "isolated";
			s.plan = 2;
			s.tentative = false;
		} else if (confirmTime) {
			cls = "room";
			s.plan = 0;
			s.tentative = false;
		} else {
			cls = "unknown";  // nothing proven yet: cautious
			s.plan = 1;
			s.tentative = true;
		}
		const char* force = getenv("BARB_OPENING_FORCE");
		if (force != nullptr) {
			s.plan = (strcmp(force, "steady") == 0) ? 1 : (strcmp(force, "eco") == 0) ? 2 : 0;
			s.tentative = false;
		}
		if (first) {
			s.phase = (s.plan > 0) ? 1 : 3;
		} else if (s.plan == 0) {
			s.phase = 3;  // room confirmed: default rules
		} else if (oldPlan != s.plan) {
			s.phase = 1;
		}
		if (first || (oldPlan != s.plan) || (wasTentative && !s.tentative)) {
			c->LOG("[OPENING] ai=%d t=%d:%02d class=%s plan=%s%s rivals=%d area=%.0f%% pressure=%.0f%s",
					ai, frame / 1800, (frame / 30) % 60, cls, (s.plan == 1) ? "steady" : (s.plan == 2) ? "eco" : "default",
					s.tentative ? " (tentative)" : "", (int)rivals.size(), areaPct, pressure,
					(force != nullptr) ? " (forced)" : "");  // test-only - REMOVE BEFORE UPSTREAM
		}
	}

	if ((s.plan <= 0) || (s.phase >= 3)) {
		return 0;
	}
	const bool eco = (s.plan == 2);
	int cons = 0, army = 0;
	for (const auto& kv : c->GetTeamUnits()) {
		const CCircuitDef* d = kv.second->GetCircuitDef();
		if (!d->IsMobile() || d->IsRoleComm() || d->IsAbleToFly()) continue;
		if (d->IsBuilder()) {
			++cons;
		} else if (d->IsAttacker()) {
			++army;
			s.armySeen.insert(kv.first);  // batch18p3
		}
	}
	const int built = (int)s.armySeen.size();  // batch18p3 combat units built so far
	s.armyUnits = built;

	const float armyCost = c->GetMilitaryManager()->GetArmyCost();
	const int target = (int)BarbOpenEnv(eco ? "BARB_ECO_CONS" : "BARB_STEADY_CONS", eco ? 12.f : 10.f);
	const bool t2 = c->GetFactoryManager()->GetNoT1FacCount() > 0;
	const bool late = frame >= FRAMES_PER_SEC * 60 * (int)BarbOpenEnv("BARB_OPENING_END_MIN", 15.f);
	if (t2 || late || (cons >= target)) {
		s.phase = 3;
		c->LOG("[OPENING] ai=%d t=%d:%02d %s done (%s): constructors=%d army=%.0f forced=%d", ai, frame / 1800, (frame / 30) % 60,
				eco ? "eco" : "steady", t2 ? "T2" : late ? "time" : "target", cons, armyCost, s.forced);  // test-only - REMOVE BEFORE UPSTREAM
		return 0;
	}
	float pressure = 0.f;   // batch18p4 armed enemies within 1500 of base
	float enemyNear = 0.f;  // batch18p4 ... within 600
	for (const auto& ekv : c->GetMapManager()->GetHostileUnits()) {
		const CEnemyUnit* e = ekv.second;
		if (e->IsHidden() || !e->IsInRadarOrLOS()) continue;
		const CCircuitDef* ed = e->GetCircuitDef();
		if ((ed != nullptr) && (!ed->IsMobile() || !ed->IsAttacker() || ed->IsAbleToFly())) continue;
		const float sq = e->GetPos().SqDistance2D(basePos);
		const float ec = (ed != nullptr) ? std::max(e->GetCost(), 1.f) : 50.f;
		if (sq < SQUARE(1500.f)) {
			pressure += ec;
		}
		if (sq < SQUARE(600.f)) {
			enemyNear += ec;
		}
	}
	float ownNear = 0.f;  // batch18p4 our armed units and defences within 600 of base
	for (const auto& kv : c->GetTeamUnits()) {
		const CCircuitDef* d = kv.second->GetCircuitDef();
		if (d->IsRoleComm() || !d->IsAttacker() || d->IsAbleToFly() || !kv.second->IsFinished()) continue;
		if (kv.second->GetPos(frame).SqDistance2D(basePos) < SQUARE(600.f)) {
			ownNear += d->GetCostM();
		}
	}
	if ((pressure >= s.peakThreat) || (frame - s.peakFrame > FRAMES_PER_SEC * 120)) {
		s.peakThreat = pressure;
		s.peakFrame = frame;
	}
	const bool danger = (enemyNear >= 100.f) && (enemyNear > ownNear);
	const float floorArmy = BarbOpenEnv(eco ? "BARB_ECO_ARMY" : "BARB_STEADY_ARMY", eco ? 200.f : 300.f);
	const float secure = std::max(floorArmy, std::min(s.peakThreat, BarbOpenEnv("BARB_STEADY_ARMY_MAX", 1200.f)));
	const int mix = (int)BarbOpenEnv(eco ? "BARB_ECO_MIX" : "BARB_STEADY_MIX", eco ? 1.f : 2.f);
	const bool holdOver = frame >= FRAMES_PER_SEC * (int)BarbOpenEnv(eco ? "BARB_ECO_HOLD_SEC" : "BARB_STEADY_HOLD_SEC", eco ? 180.f : 270.f);
	const bool secured = (armyCost >= secure) && !danger;
	const bool outnumbered = (pressure >= 300.f) && (pressure > armyCost * BarbOpenEnv("BARB_STEADY_OUTNUMBER", 1.5f));  // batch18p5
	const bool holdMax = frame >= FRAMES_PER_SEC * (int)BarbOpenEnv("BARB_STEADY_HOLD_MAX_SEC", 480.f);
	if ((s.phase == 1) && (secured || (holdOver && !outnumbered) || holdMax)) {

		s.phase = 2;
		s.conMark = built - mix;  // the first mixed constructor comes right away
		c->LOG("[OPENING] ai=%d t=%d:%02d %s front %s: army=%.0f need=%.0f units=%d constructors=%d near=%.0f/%.0f -> mixing",
				ai, frame / 1800, (frame / 30) % 60, eco ? "eco" : "steady",
				secured ? "secure" : ((holdOver && !outnumbered) ? "hold time up" : "hold max (outnumbered)"),

				armyCost, secure, army, cons, enemyNear, ownNear);
  // test-only - REMOVE BEFORE UPSTREAM
	}
	if (frame >= s.nextLog) {
		s.nextLog = frame + FRAMES_PER_SEC * 60;
		c->LOG("[OPENING] ai=%d t=%d:%02d %s phase=%d constructors=%d/%d army=%.0f units=%d built=%d pressure=%.0f forced=%d",
				ai, frame / 1800, (frame / 30) % 60, eco ? "eco" : "steady", s.phase, cons, target, armyCost, army, built, pressure, s.forced);
  // test-only - REMOVE BEFORE UPSTREAM
	}
	if (danger) {  // batch18p4 only a raid that outweighs what is at home pauses constructors
		return (cons < 1) ? 1 : -1;
	}

	if (cons < 2) {
		return 1;  // the first 2 constructors, sent off with their jobs
	}
	if (s.phase == 1) {
		return -1;  // army until the front is secure
	}
	return (built - s.conMark >= mix) ? 1 : 0;  // mixing: one constructor per `mix` combat units built (batch18p3)

}

CRecruitTask* CFactoryManager::UpdateBuildPower(CCircuitUnit* unit, bool isActive)
{
	if (!CanEnqueueTask() && (barbOpenForce == 0)) {  // batch18p a forced constructor skips the queue cap
		return nullptr;
	}
	if ((barbOpenForce == 0) && (BarbOpeningWant(circuit, unit) < 0)) {  // batch18p [OPENING] hold constructors
		return nullptr;
	}


	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	const float metalIncome = std::min(economyMgr->GetAvgMetalIncome(), economyMgr->GetAvgEnergyIncome());
	const int r = rand();
	if ((barbOpenForce == 0)  // batch18p [OPENING] a forced constructor skips the income rule and the coin flip
		&& ((circuit->GetBuilderManager()->GetBuildPower() >= metalIncome * bpRatio)
			|| (isActive && (r >= RAND_MAX / 2))))
	{
		return nullptr;
	}


	auto it = factoryDefs.find(unit->GetCircuitDef()->GetId());
	if (it == factoryDefs.end()) {
		return nullptr;
	}
	CCircuitDef* buildDef = GetFacRoleDef(ROLE_TYPE(BUILDER), it->second);
	if ((buildDef != nullptr) && buildDef->IsAbleToFly()) {  // batch17o5c: air constructors only in the air endgame, at most 2
		int nAirCon = 0;
		for (const auto& kv : circuit->GetTeamUnits()) {
			const CCircuitDef* cd = kv.second->GetCircuitDef();
			if (cd->IsAbleToFly() && cd->IsBuilder()) {
				++nAirCon;
			}
		}
		if (!circuit->GetEnemyManager()->IsAirEndgame() || (nAirCon >= 2)) {
			return nullptr;
		}
	}

	if ((buildDef != nullptr) && buildDef->IsAvailable(circuit->GetLastFrame())) {
		const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
		CTerrainManager* terrainMgr = circuit->GetTerrainManager();
		if (!terrainMgr->CanBeBuiltAt(buildDef, pos, unit->GetCircuitDef()->GetBuildDistance())) {
			return nullptr;
		}
#ifdef FACTORY_CHOICE
		circuit->LOG("choice = %s | %f < %f or (%i and %i < %i)", buildDef->GetDef()->GetName(),
				circuit->GetBuilderManager()->GetBuildPower(), metalIncome * bpRatio, isActive, r, RAND_MAX / 2);
#endif
		return Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::BUILDPOWER, CRecruitTask::Priority::NORMAL, buildDef, pos, 64.f));
	}
	return nullptr;
}

CRecruitTask* CFactoryManager::UpdateFirePower(CCircuitUnit* builder, bool isActive)
{
	if (!CanEnqueueTask()) {
		return nullptr;
	}

	CFactoryManager* factoryMgr = circuit->IsSlave() ? circuit->GetAllyTeam()->GetLeader()->GetFactoryManager() : this;
	SRecruitDef result = factoryMgr->RequiredFireDef(builder, isActive);
	if (result.id < 0) {
		return nullptr;
	}

	CCircuitDef* buildDef = circuit->GetCircuitDef(result.id);
	if ((buildDef != nullptr) && BarbIsHeavyCandidate(buildDef)) {  // [HEAVY SHARE] batch18j: count combat orders
		const bool hv = (buildDef->GetHealth() >= 900.f);
		++barbCbAll[circuit];
		if (hv) {
			++barbHvAll[circuit];
		}
		if (BarbHeavyShareOn(circuit)) {
			const int f = circuit->GetLastFrame();
			circuit->LOG("[HEAVY] ai=%d t=%d:%02d %s heavy=%d share=%d/%d mixShort=%d", circuit->GetSkirmishAIId(), f / 1800, (f / 30) % 60,
					buildDef->GetDef()->GetName(), hv ? 1 : 0, barbHvAll[circuit], barbCbAll[circuit],
					barbMixShort.count(circuit) ? (barbMixShort[circuit] ? 1 : 0) : -1);  // test-only - REMOVE BEFORE UPSTREAM; batch18j2

		}
	}

	const AIFloat3& pos = builder->GetPos(circuit->GetLastFrame());
	float radius = std::max(builder->GetCircuitDef()->GetMoveXSize(), builder->GetCircuitDef()->GetMoveZSize()) * SQUARE_SIZE / 2;
	// FIXME CCircuitDef::RoleType <-> CRecruitTask::RecruitType relations
	return Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::FIREPOWER, result.priority, buildDef, pos, radius));
}

bool CFactoryManager::IsHighPriority(CAllyUnit* unit) const
{
	auto it = unfinishedUnits.find(unit);
	if (it == unfinishedUnits.end()) {
		return false;
	}
	return IBuilderTask::Priority::HIGH == it->second->GetPriority();
}

CCircuitDef* CFactoryManager::GetFactoryToBuild(AIFloat3 position, bool isStart, bool isReset)
{
	return static_cast<CFactoryScript*>(script)->GetFactoryToBuild(position, isStart, isReset);
}

void CFactoryManager::AddFactory(const CCircuitDef* cdef)
{
	factoryData->AddFactory(cdef);
}

void CFactoryManager::DelFactory(const CCircuitDef* cdef)
{
	factoryData->DelFactory(cdef);
}

bool CFactoryManager::IsT1Factory(const CCircuitDef* cdef)
{
	auto it = factoryDefs.find(cdef->GetId());
	if (it != factoryDefs.end()) {
		return it->second.isT1;
	}
	return false;
}

CCircuitDef* CFactoryManager::GetRoleDef(const CCircuitDef* facDef, CCircuitDef::RoleT role) const
{
	auto it = factoryDefs.find(facDef->GetId());
	return (it != factoryDefs.end()) ? GetFacRoleDef(role, it->second) : nullptr;
}

CCircuitDef* CFactoryManager::GetLandDef(const CCircuitDef* facDef) const
{
	auto it = factoryDefs.find(facDef->GetId());
	return (it != factoryDefs.end()) ? it->second.landDef : nullptr;
}

CCircuitDef* CFactoryManager::GetWaterDef(const CCircuitDef* facDef) const
{
	auto it = factoryDefs.find(facDef->GetId());
	return (it != factoryDefs.end()) ? it->second.waterDef : nullptr;
}

CCircuitDef* CFactoryManager::GetRepresenter(const CCircuitDef* facDef) const
{
	CCircuitDef* landDef = GetLandDef(facDef);
	if (landDef != nullptr) {
		if (landDef->GetMobileId() < 0) {
			return landDef;
		} else {
			CTerrainManager* terrainMgr = circuit->GetTerrainManager();
			SArea* area = terrainMgr->GetMobileTypeById(landDef->GetMobileId())->areaLargest;
			// FIXME: area->percentOfMap < 40.0 doesn't seem right as water identifier
			return ((area == nullptr) || (area->percentOfMap < terrainMgr->GetMinLandPercent())) ? GetWaterDef(facDef) : landDef;
		}
	} else {
		return GetWaterDef(facDef);
	}
}

CCircuitDef* CFactoryManager::GetLargestDef(const CCircuitDef* facDef) const
{
	auto it = factoryDefs.find(facDef->GetId());
	if (it == factoryDefs.end()) {
		return nullptr;
	}
	int maxSize = -1;
	CCircuitDef* largestDef = nullptr;
	for (CCircuitDef* bd : it->second.buildDefs) {
		int size = std::max(bd->GetMoveXSize(), bd->GetMoveZSize());
		if (size > maxSize) {
			maxSize = size;
			largestDef = bd;
		}
	}
	return largestDef;
}

const CFactoryManager::SFactoryDef* CFactoryManager::GetFactoryDef(CCircuitDef* facDef) const
{
	auto itF = factoryDefs.find(facDef->GetId());
	if (itF == factoryDefs.end()) {
		return nullptr;
	}
	return &itF->second;
}

const std::vector<float>* CFactoryManager::GetTierWeights(CCircuitDef* facDef, int surfType, int tier) const
{
	const SFactoryDef* sfac = GetFactoryDef(facDef);
	if (sfac == nullptr) {
		return nullptr;
	}

	const SFactoryDef::Tiers* tiers;
	switch (surfType) {
		case SFactoryDef::ESurfType::AIR: {
			tiers = &sfac->airTiers;
		} break;
		case SFactoryDef::ESurfType::LAND: {
			tiers = &sfac->landTiers;
		} break;
		case SFactoryDef::ESurfType::WATER: {
			tiers = &sfac->waterTiers;
		} break;
		default:
			return nullptr;
	}

	auto it = tiers->find(tier);
	if (it == tiers->end()) {
		return nullptr;
	}
	return &it->second;
}

CCircuitDef* CFactoryManager::DefaultGetFactoryToBuild(const AIFloat3& position, bool isStart, bool isReset)
{
	CCircuitDef* facDef = factoryData->GetFactoryToBuild(circuit, position, isStart, isReset);
	if ((facDef == nullptr) && geom::is_valid(position)) {
		facDef = factoryData->GetFactoryToBuild(circuit, -RgtVector, isStart, isReset);
	}
	return facDef;
}

void CFactoryManager::EnableFactory(CCircuitUnit* unit)
{
	// check nanos around
	std::map<CCircuitDef*, SAssistant> nanos;
	const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
	COOAICallback* clb = circuit->GetCallback();
	auto& units = clb->GetFriendlyUnitsIn(pos, GetAssistRange() * 0.9f);
	int teamId = circuit->GetTeamId();
	for (Unit* nano : units) {
		int unitId = nano->GetUnitId();
		CCircuitDef* nDef = circuit->GetCircuitDef(clb->Unit_GetDefId(unitId));
		if (nDef->IsAssist() && (nano->GetTeam() == teamId) && !nano->IsBeingBuilt()) {
			CCircuitUnit* ass = circuit->GetTeamUnit(unitId);
			// NOTE: OOAICallback::GetFriendlyUnits may return yet unregistered units created in GamePreload
			if (ass != nullptr) {
				SAssistant& assist = nanos[nDef];
				assist.units.insert(ass);
			}
		}
		delete nano;
	}
//	utils::free_clear(units);

	float facWorkerTime = unit->GetCircuitDef()->GetWorkerTime();
	float miRequire;
	float eiRequire;
	CCircuitDef* reprDef = GetRepresenter(unit->GetCircuitDef());
	if (reprDef == nullptr) {
		miRequire = unit->GetCircuitDef()->GetBuildSpeed();
		eiRequire = miRequire / circuit->GetEconomyManager()->GetEcoEM();
	} else {
		const float buildTime = reprDef->GetBuildTime() / facWorkerTime;
		miRequire = reprDef->GetCostM() / buildTime;
		eiRequire = reprDef->GetCostE() / buildTime;
	}
	float miRequireTotal = miRequire;
	float eiRequireTotal = eiRequire;
	unsigned int nanoSize = 0;
	for (auto& kv : nanos) {
		const float mod = kv.first->GetWorkerTime() / facWorkerTime;
		kv.second.incomeMod = mod;
		const float metalUse = miRequire * mod;
		const float energyUse = eiRequire * mod + kv.first->GetUpkeepE();
		miRequireTotal += metalUse;
		eiRequireTotal += energyUse;
		nanoSize += kv.second.units.size();

		for (CCircuitUnit* ass : kv.second.units) {
			SAssistToFactory& af = assists[ass];
			if (af.factories.empty()) {
				af.metalRequire = metalUse;
				af.energyRequire = energyUse;
				metalRequire += metalUse;
				energyRequire += energyUse;
			} else {
				if (af.metalRequire < metalUse) {
					metalRequire += metalUse - af.metalRequire;
					af.metalRequire = metalUse;
				}
				if (af.energyRequire < energyUse) {
					energyRequire += energyUse - af.energyRequire;
					af.energyRequire = energyUse;
				}
			}
			af.factories.insert(unit);
		}
	}

	metalRequire += miRequire;
	energyRequire += eiRequire;

	if (factories.empty()) {
		AIFloat3 barbBase = pos;  // batch18t [BASE AT START] keep the base and its first defences by the start extractors
		const AIFloat3 barbStart = circuit->GetSetupManager()->GetStartPos();
		const float barbD = pos.distance2D(barbStart);
		if (!BarbOff(circuit, "BARB_NO_BASE_AT_START") && (barbD > 200.f) && (barbD < 900.f)) {
			barbBase = barbStart;
			const int f = circuit->GetLastFrame();
			circuit->LOG("[BASE AT START] ai=%d t=%d:%02d first factory %.0f from start: base and base defence at the start %.0f,%.0f",
					circuit->GetSkirmishAIId(), f / 1800, (f / 30) % 60, barbD, barbStart.x, barbStart.z);  // test-only - REMOVE BEFORE UPSTREAM
		}
		circuit->GetSetupManager()->SetBasePos(barbBase);
		circuit->GetMilitaryManager()->MakeBaseDefence(barbBase);
	}


	auto it = factoryDefs.find(unit->GetCircuitDef()->GetId());
	if (it != factoryDefs.end()) {
		const SFactoryDef& facDef = it->second;
		factories.emplace_back(unit, nanos, nanoSize, facDef.nanoCount, GetFacRoleDef(ROLE_TYPE(BUILDER), facDef),
				miRequire, eiRequire, miRequireTotal, eiRequireTotal);
	} else {
		factories.emplace_back(unit, nanos, nanoSize, 0, nullptr, 0.f, 0.f, 0.f, 0.f);
	}

	if (!IsT1Factory(unit->GetCircuitDef())) {
		noT1FacCount++;
	}

	if (unit->GetCircuitDef()->GetMobileId() < 0) {
		validAir.insert(unit);
	}
}

void CFactoryManager::DisableFactory(CCircuitUnit* unit)
{
	std::vector<CRecruitTask*> garbageTasks;
	for (CRecruitTask* task : factoryTasks) {
		if (task->GetAssignees().empty()) {
			garbageTasks.push_back(task);
		}
	}
	for (CRecruitTask* task : garbageTasks) {
		AbortTask(task);
	}

	auto checkBuilderFactory = [this](const int frame) {
		CBuilderManager* builderMgr = this->circuit->GetBuilderManager();
		// check if any factory with builders left
		bool hasBuilder = false;
		for (SFactory& fac : factories) {
			if ((fac.builder != nullptr) && fac.builder->IsAvailable(frame)) {
				hasBuilder = true;
				break;
			}
		}
		if (!hasBuilder) {
			// check queued factories
			std::set<IBuilderTask*> tasks = builderMgr->GetTasks(IBuilderTask::BuildType::FACTORY);
			for (IBuilderTask* task : tasks) {
				auto it = factoryDefs.find(task->GetBuildDef()->GetId());
				if (it != factoryDefs.end()) {
					const SFactoryDef& facDef = it->second;
					CCircuitDef* bdef = GetFacRoleDef(ROLE_TYPE(BUILDER), facDef);
					hasBuilder = ((bdef != nullptr) && bdef->IsAvailable(frame));
					if (hasBuilder) {
						break;
					} else if (task->GetTarget() == nullptr) {
						{ extern const char* barbAbortWhy; barbAbortWhy = "no-builder-def"; }  // batch18o [FAC ABORT]
						builderMgr->AbortTask(task);

					}
				}
			}
			if (!hasBuilder) {
				// queue new factory with builder
				CCircuitDef* facDef = GetFactoryToBuild(-RgtVector, true, true);
				if (facDef != nullptr) {
					builderMgr->Enqueue(TaskB::Factory(IBuilderTask::Priority::NOW, facDef, -RgtVector, GetRepresenter(facDef)));
				}
			}
		}
	};

	if (unit->GetTask()->GetType() == IUnitTask::Type::NIL) {
		checkBuilderFactory(circuit->GetLastFrame());
		return;
	}

	for (auto it = factories.begin(); it != factories.end(); ++it) {
		if (it->unit != unit) {
			continue;
		}

		metalRequire -= it->miRequire;
		energyRequire -= it->eiRequire;

		for (auto& kv : it->nanos) {
			for (CCircuitUnit* ass : kv.second.units) {
				SAssistToFactory& af = assists[ass];
				af.factories.erase(unit);
				if (af.factories.empty()) {
					metalRequire -= af.metalRequire;
					energyRequire -= af.energyRequire;
					af.metalRequire = 0.f;
					af.energyRequire = 0.f;
				} else {
					float maxMetalUse = 0.f;
					float maxEnergyUse = 0.f;
					for (CCircuitUnit* fac : af.factories) {
						auto fit = factories.begin();  // FIXME: Nested loops
						while ((fit->unit != fac) && (fit != factories.end())) {
							++fit;
						}
						if (fit != factories.end()) {
							const float mod = fit->nanos[ass->GetCircuitDef()].incomeMod;
							maxMetalUse = std::max(maxMetalUse, fit->miRequire * mod);
							maxEnergyUse = std::max(maxEnergyUse, fit->eiRequire * mod + ass->GetCircuitDef()->GetUpkeepE());
						}
					}
					metalRequire -= af.metalRequire - maxMetalUse;
					energyRequire -= af.energyRequire - maxEnergyUse;
					af.metalRequire = maxMetalUse;
					af.energyRequire = maxEnergyUse;
				}
			}
		}

		*it = factories.back();
		factories.pop_back();
		break;
	}

	if (!factories.empty()) {
		const AIFloat3& pos = factories.front().unit->GetPos(circuit->GetLastFrame());
		circuit->GetSetupManager()->SetBasePos(pos);
	}

	if (!IsT1Factory(unit->GetCircuitDef())) {
		noT1FacCount--;
	}

	if (unit->GetCircuitDef()->GetMobileId() < 0) {
		validAir.erase(unit);
	}

	checkBuilderFactory(circuit->GetLastFrame());
}

IUnitTask* CFactoryManager::DefaultMakeTask(CCircuitUnit* unit)
{
	const IUnitTask* task = nullptr;

	if (unit->GetCircuitDef()->IsAssist()) {
		task = CreateAssistTask(unit);

	} else {
		if (BarbOpeningWant(circuit, unit) > 0) {  // batch18p [OPENING] the plan's constructor goes ahead of queued orders
			barbOpenForce = 1;
			CRecruitTask* barbCon = UpdateBuildPower(unit, true);
			barbOpenForce = 0;
			if (barbCon != nullptr) {
				SBarbOpening& bo = barbOpen[circuit->GetSkirmishAIId()];
				bo.conMark = bo.armyUnits;
				++bo.forced;
				return barbCon;
			}
		}
		if ((noT1FacCount > 0) && IsT1Factory(unit->GetCircuitDef())) {  // batch18o [RECON GATE] test-only - REMOVE BEFORE UPSTREAM

			static std::map<int, int> barbGateNext;
			const int fr = circuit->GetLastFrame();
			int& gn = barbGateNext[unit->GetId()];
			if (fr >= gn) {
				gn = fr + FRAMES_PER_SEC * 60;
				CEconomyManager* em = circuit->GetEconomyManager();
				const bool ground = unit->GetCircuitDef()->GetMobileId() >= 0;
				int fit = 0;
				const char* fitName = "-";
				for (const CRecruitTask* candy : factoryTasks) {
					if (candy->CanAssignTo(unit)) {
						if (fit++ == 0) {
							fitName = candy->GetBuildDef()->GetDef()->GetName();
						}
					}
				}
				extern bool BarbProjectPause(CCircuitAI* c);
				circuit->LOG("[RECON GATE] ai=%d t=%d:%02d %s queuedFit=%d (%s) project=%d airPause=%d mEmpty=%d inc=%.1f pull=%.1f tasks=%d/%d",
						circuit->GetSkirmishAIId(), fr / 1800, (fr / 30) % 60, unit->GetCircuitDef()->GetDef()->GetName(), fit, fitName,
						(ground && BarbProjectPause(circuit)) ? 1 : 0, (ground && circuit->GetEnemyManager()->IsAirEndgamePause()) ? 1 : 0,
						em->IsMetalEmpty() ? 1 : 0, em->GetAvgMetalIncome(), em->GetMetalPull(), (int)factoryTasks.size(), (int)factories.size() * 2);
			}
		}
		for (const CRecruitTask* candy : factoryTasks) {
			if (candy->CanAssignTo(unit)) {
				task = candy;
				break;
			}
		}
		if (task == nullptr) {
			task = CreateFactoryTask(unit);
		}
	}


	return const_cast<IUnitTask*>(task);  // if nullptr then continue to Wait (or Idle)
}

bool BarbProjectPause(CCircuitAI* c);  // CircuitAI.cpp batch15 [PROJECT]

IUnitTask* CFactoryManager::CreateFactoryTask(CCircuitUnit* unit)
{
	if ((unit->GetCircuitDef()->GetMobileId() >= 0) && BarbProjectPause(circuit)) {  // batch15 [PROJECT] saving for a project
		return Enqueue(TaskS::Wait(false, FRAMES_PER_SEC * 5));
	}
	if ((unit->GetCircuitDef()->GetMobileId() >= 0) && circuit->GetEnemyManager()->IsAirEndgamePause()) {  // [AIR ENDGAME]
		return Enqueue(TaskS::Wait(false, FRAMES_PER_SEC * 10));  // ground factory waits while air plants take the metal
	}
	if (unit->GetCircuitDef()->GetMobileId() < 0) {
		if (circuit->GetEnemyManager()->IsAirValid()) {
			if (validAir.find(unit) == validAir.end()) {
				EnableFactory(unit);
			}
		} else {
			if (validAir.find(unit) != validAir.end()) {
				DisableFactory(unit);
			}
			return Enqueue(TaskS::Wait(false, FRAMES_PER_SEC * 10));
		}
	}

	const bool isActive = (noT1FacCount <= 0) || !IsT1Factory(unit->GetCircuitDef());

	IUnitTask* task = UpdateBuildPower(unit, isActive);
	if (task != nullptr) {
		return task;
	}

	{  // [AIR FIRST] batch18m4 + [T1 RECON] batch18n
		const int frame = circuit->GetLastFrame();
		const bool isAirFac = unit->GetCircuitDef()->GetMobileId() < 0;
		CEconomyManager* em = circuit->GetEconomyManager();
		const bool mStall = em->IsMetalEmpty() && (em->GetAvgMetalIncome() * 1.2f < em->GetMetalPull());
		auto envF = [](const char* k, float d) { const char* v = getenv(k); return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : d; };
		auto itF = factoryDefs.find(unit->GetCircuitDef()->GetId());
		const bool barbReconFree = !isActive && !BarbOff(circuit, "BARB_NO_T1_RECON")  // batch18o2 recon skips the queue cap and the metal gate
				&& (getenv("BARB_T1_RECON_STRICT") == nullptr);
		if ((itF != factoryDefs.end()) && ((!mStall && CanEnqueueTask()) || barbReconFree)) {

			const std::vector<CCircuitDef*>& bdefs = itF->second.buildDefs;
			const AIFloat3& fpos = unit->GetPos(frame);
			const float frad = std::max(unit->GetCircuitDef()->GetMoveXSize(), unit->GetCircuitDef()->GetMoveZSize()) * SQUARE_SIZE / 2;
			int nFighter = 0;
			if (isAirFac) {
				for (const auto& kv : circuit->GetTeamUnits()) {
					const CCircuitDef* cd = kv.second->GetCircuitDef();
					if (cd->IsAbleToFly() && cd->IsRoleAA() && !cd->IsBuilder()) {
						++nFighter;
					}
				}
			}
			auto isFighter = [](const CCircuitDef* bd) { return bd->IsMobile() && bd->IsAbleToFly() && bd->IsRoleAA() && !bd->IsBuilder(); };
			if (isAirFac && !BarbOff(circuit, "BARB_NO_AIR_FIRST") && (nFighter < (int)envF("BARB_AIR_FIGHTERS_FIRST", 3.f))) {
				CCircuitDef* fig = nullptr;  // cheapest fighter this plant makes
				for (CCircuitDef* bd : bdefs) {
					if (isFighter(bd) && bd->IsAvailable(frame) && ((fig == nullptr) || (bd->GetCostM() < fig->GetCostM()))) {
						fig = bd;
					}
				}
				if (fig != nullptr) {
					circuit->LOG("[AIR FIRST] ai=%d t=%d:%02d %s builds %s (fighters %d)", circuit->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60,
							unit->GetCircuitDef()->GetDef()->GetName(), fig->GetDef()->GetName(), nFighter);  // test-only - REMOVE BEFORE UPSTREAM
					return Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::FIREPOWER, CRecruitTask::Priority::NORMAL, fig, fpos, frad));
				}
			}
			static std::map<int, int> barbReconNext;  // factory unit id -> next frame
			int& rn = barbReconNext[unit->GetId()];
			if (!isActive && !BarbOff(circuit, "BARB_NO_T1_RECON") && (frame >= rn)) {
				rn = frame + FRAMES_PER_SEC * (int)envF("BARB_T1_RECON_SEC", 45.f);
				float w[4] = {35.f, 25.f, 35.f, 5.f};  // scout, rez, raider (fighter from air plants), radar/jammer
				if (const char* mx = getenv("BARB_T1_RECON_MIX")) {
					sscanf(mx, "%f,%f,%f,%f", &w[0], &w[1], &w[2], &w[3]);
				}
				std::vector<CCircuitDef*> cat[4];
				for (CCircuitDef* bd : bdefs) {
					if (!bd->IsMobile() || !bd->IsAvailable(frame)) {
						continue;
					}
					if (bd->IsAbleToResurrect()) {
						cat[1].push_back(bd);
					} else if (bd->IsBuilder()) {
						continue;
					} else if (bd->IsRoleScout()) {
						cat[0].push_back(bd);
					} else if (isAirFac ? isFighter(bd) : (bd->IsRoleRaider() && bd->IsAttacker())) {
						cat[2].push_back(bd);
					} else if (bd->IsRoleSupport() && !bd->IsAttacker()) {
						cat[3].push_back(bd);
					}
				}
				float total = 0.f;
				for (int i = 0; i < 4; ++i) {
					total += cat[i].empty() ? 0.f : w[i];
				}
				if (total > 0.f) {
					float dice = (float)rand() / RAND_MAX * total;
					int ci = 0;
					for (; ci < 3; ++ci) {
						if (cat[ci].empty()) continue;
						dice -= w[ci];
						if (dice < 0.f) break;
					}
					while (cat[ci].empty() && (ci > 0)) --ci;
					if (!cat[ci].empty()) {
						CCircuitDef* pick = cat[ci][0];  // cheapest of the kind
						for (CCircuitDef* bd : cat[ci]) {
							if (bd->GetCostM() < pick->GetCostM()) {
								pick = bd;
							}
						}
						const char* cn[4] = {"scout", "rez", isAirFac ? "fighter" : "raider", "radar"};
						circuit->LOG("[T1 RECON] ai=%d t=%d:%02d %s builds %s (%s)", circuit->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60,
								unit->GetCircuitDef()->GetDef()->GetName(), pick->GetDef()->GetName(), cn[ci]);  // test-only - REMOVE BEFORE UPSTREAM
						return Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::FIREPOWER, CRecruitTask::Priority::LOW, pick, fpos, frad));
					}
				}
			}
		}
	}


	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	const bool isStalling = economyMgr->IsMetalEmpty() &&
							(economyMgr->GetAvgMetalIncome() * 1.2f < economyMgr->GetMetalPull()) &&
							(metalPull * economyMgr->GetPullMtoS() > circuit->GetBuilderManager()->GetMetalPull());
	const bool isNotReady = !economyMgr->IsExcessed() || isStalling;
	if (isNotReady) {
		return Enqueue(TaskS::Wait(false, FRAMES_PER_SEC * 3));
	}

	task = UpdateFirePower(unit, isActive);
	if (task != nullptr) {
		return task;
	}

	return Enqueue(TaskS::Wait(false, isActive ? (FRAMES_PER_SEC * 3) : (FRAMES_PER_SEC * 10)));
}

IUnitTask* CFactoryManager::CreateAssistTask(CCircuitUnit* unit)
{
	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	bool isMetalEmpty = economyMgr->IsMetalEmpty();
	CAllyUnit* repairTarget = nullptr;
	CAllyUnit* buildTarget = nullptr;
	const AIFloat3& pos = unit->GetPos(circuit->GetLastFrame());
	float radius = unit->GetCircuitDef()->GetBuildDistance();

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	CCircuitDef* terraDef = builderMgr->GetTerraDef();
	const float maxCost = MAX_BUILD_SEC * economyMgr->GetAvgMetalIncome() * economyMgr->GetEcoFactor();
	float curCost = std::numeric_limits<float>::max();
	circuit->UpdateFriendlyUnits();
	// NOTE: OOAICallback::GetFriendlyUnitsIn depends on unit's radius
	auto& units = circuit->GetCallback()->GetFriendlyUnitsIn(pos, radius * 0.9f);
	for (Unit* u : units) {
		auto [cand, isTeam] = circuit->GetTeamOrAllyUnit(u);
		if ((cand == nullptr) || (cand == unit)
			|| builderMgr->IsReclaimUnit(cand)
			|| (isTeam ? static_cast<CCircuitUnit*>(cand)->IsAttrNoRepair() : cand->GetCircuitDef()->IsAttrNoRepair()))
		{
			continue;
		}
		if (u->IsBeingBuilt()) {
			CCircuitDef* cdef = cand->GetCircuitDef();
			const float maxHealth = u->GetMaxHealth();
			const float buildTime = cdef->GetBuildTime() * (maxHealth - u->GetHealth()) / maxHealth;
			if (buildTime >= curCost) {
				continue;
			}
			if (IsHighPriority(cand) ||
				(!isMetalEmpty && cdef->IsAssistable()) ||
				(*cdef == *terraDef) ||
				(buildTime < maxCost))
			{
				curCost = buildTime;
				buildTarget = cand;
			}
		} else if ((repairTarget == nullptr) && (u->GetHealth() < u->GetMaxHealth())) {
			repairTarget = cand;
			if (isMetalEmpty) {
				break;
			}
		}
	}
	utils::free(units);
	if (/*!isMetalEmpty && */(buildTarget != nullptr)) {
		// Construction task
		IBuilderTask::Priority priority = buildTarget->GetCircuitDef()->IsMobile() ?
										  IBuilderTask::Priority::HIGH :
										  IBuilderTask::Priority::NORMAL;
		return Enqueue(TaskS::Repair(priority, buildTarget));
	}
	if (repairTarget != nullptr) {
		// Repair task
		return Enqueue(TaskS::Repair(IBuilderTask::Priority::NORMAL, repairTarget));
	}
	if (isMetalEmpty) {
		// Reclaim task
		if (circuit->GetCallback()->IsFeaturesIn(pos, radius) && !builderMgr->IsResurrect(pos, radius)) {
			return Enqueue(TaskS::Reclaim(IBuilderTask::Priority::NORMAL, pos, radius));
		}
	}

	return Enqueue(TaskS::Wait(false, FRAMES_PER_SEC * 3));
}

void CFactoryManager::Watchdog()
{
	ZoneScopedN(__PRETTY_FUNCTION__);

	auto checkIdler = [this](CCircuitUnit* unit) {
		if (unit->GetTask()->GetType() == IUnitTask::Type::PLAYER) {
			return;
		}
		if (!this->circuit->GetCallback()->Unit_HasCommands(unit->GetId())) {
			UnitIdle(unit);
		}
	};

	for (SFactory& fac : factories) {
		checkIdler(fac.unit);
	}

	for (auto& kv : assists) {
		checkIdler(kv.first);
	}
}

void CFactoryManager::SetLastRequiredDef(CCircuitDef::Id facId, CCircuitDef* cdef,
		const std::vector<float>& probs, bool isResp)
{
	SFireDef& lastDef = lastFireDef[facId];
	lastDef.cdef = cdef;
	lastDef.probs = &probs;
	lastDef.buildCount = 0;
	lastDef.isResponse = isResp;
}

std::pair<CCircuitDef*, bool> CFactoryManager::GetLastRequiredDef(CCircuitDef::Id facId,
		const std::vector<float>& probs, const std::function<bool (CCircuitDef*)>& isAvailable)
{
	SFireDef& lastDef = lastFireDef[facId];
	if ((lastDef.cdef != nullptr) && (++lastDef.buildCount < numBatch) && isAvailable(lastDef.cdef)
		&& (!lastDef.isResponse || ((&probs == lastDef.probs) && (circuit->GetMilitaryManager()->RoleProbability(lastDef.cdef) > 0.f))))
	{
		return std::make_pair(lastDef.cdef, lastDef.isResponse);
	}
	return std::make_pair(nullptr, false);
}

CFactoryManager::SRecruitDef CFactoryManager::RequiredFireDef(CCircuitUnit* builder, bool isActive)
{
	auto it = factoryDefs.find(builder->GetCircuitDef()->GetId());
	if (it == factoryDefs.end()) {
		return {-1};
	}
	const SFactoryDef& facDef = it->second;

	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const int frame = circuit->GetLastFrame();
	const bool isMetalFull = economyMgr->IsMetalFull();
	// spoiled by metal converters, using isEnergyStalling
//	const float energyNet = economyMgr->GetAvgEnergyIncome() - economyMgr->GetEnergyPull();
	const bool isEnergyStalling = economyMgr->IsEnergyStalling();
	const float range = builder->GetCircuitDef()->GetBuildDistance();
	const AIFloat3& pos = builder->GetPos(frame);

	const int iS = terrainMgr->GetSectorIndex(pos);
	auto isEnemyInArea = [&](CCircuitDef* bd) {
		if (isMetalFull || (frame < FRAMES_PER_SEC * 60 * 10)) {  // TODO: Change to minimum required army power
			return true;
		}
		SArea* area;
		bool isValid;
		std::tie(area, isValid) = terrainMgr->GetCurrentMapArea(bd, iS);
		return isValid && ((area == nullptr) || terrainMgr->IsEnemyInArea(area));
	};
	// [THREAT PROD] Base under threat = the enemy force seen near base (last 2 min) is bigger than our army,
	// or we are rebuilding after losing most of the army. Then: no new builders from factories (they used to
	// come in batches of 3 while the base was being overrun), and response units may cost up to the threat
	// instead of only up to our own army value (a wiped army disabled responses exactly when they were needed).
	const CCombatTask::SHomeReserve homeState = CCombatTask::GetHomeReserve(circuit);
	const bool underThreat = homeState.rebuild || ((homeState.threat > 150.f) && (homeState.army < homeState.threat));
	const unsigned int workers = circuit->GetBuilderManager()->GetWorkerCount();
	const bool barbZeroPow = !BarbOff(circuit, "BARB_NO_ZEROPOW");  // batch14 [ZERO POWER]
	const bool barbStrikeMix = (getenv("BARB_STRIKE_MIX") != nullptr) && !BarbOff(circuit, "BARB_NO_STRIKE_MIX")  // batch16i: off by default
			&& circuit->GetEnemyManager()->IsAirEndgame();  // batch16f
	auto barbIsZeroPow = [&](CCircuitDef* bd) {  // armed, not AA, combat power ~0 (paralyzer-only etc.)
		if (!barbZeroPow || !bd->IsMobile() || !(bd->IsAttacker() || bd->IsRoleAssault() || bd->IsRoleRaider())
			|| bd->IsRoleBuilder() || bd->IsRoleAA() || !bd->IsAbleToFly() || bd->IsRoleSupport())
		{
			return false;  // paralyzer-only units (corbw) count as unarmed (no real dps) but carry a combat role
		}
		static std::map<int, float> barbFacMedian;  // ai -> median power of all armed, non-AA mobile combat units (batch14d)
		auto fit = barbFacMedian.find(circuit->GetSkirmishAIId());
		if (fit == barbFacMedian.end()) {
			std::vector<float> pw;
			for (CCircuitDef& od : circuit->GetCircuitDefs()) {
				if (od.IsMobile() && od.IsAttacker() && !od.IsRoleBuilder() && !od.IsRoleAA() && (od.GetPower() > 0.f)) {
					pw.push_back(od.GetPower());
				}
			}
			std::sort(pw.begin(), pw.end());
			fit = barbFacMedian.emplace(circuit->GetSkirmishAIId(), pw.empty() ? 0.f : pw[pw.size() / 2]).first;
		}
		{
			static std::set<std::pair<int, int>> barbZeroChecked;
			if (barbZeroChecked.insert(std::make_pair(circuit->GetSkirmishAIId(), bd->GetId())).second) {
				const std::string cname(bd->GetDef()->GetName());
				circuit->LOG("[ZERO CHECK] ai=%d %s power=%.4f median=%.4f attacker=%d", circuit->GetSkirmishAIId(), cname.c_str(),
						bd->GetPower(), fit->second, bd->IsAttacker() ? 1 : 0);
			}
		}
		if (bd->GetPower() >= 0.1f * fit->second) {
			return false;
		}
		static std::set<std::pair<int, int>> barbZeroLogged;
		if (barbZeroLogged.insert(std::make_pair(circuit->GetSkirmishAIId(), bd->GetId())).second) {
			const std::string zname(bd->GetDef()->GetName());
			circuit->LOG("[ZERO POWER] ai=%d skipped %s power=%.4f median=%.4f", circuit->GetSkirmishAIId(), zname.c_str(), bd->GetPower(), fit->second);
		}
		return true;
	};
	auto isAvailableDef = [&](CCircuitDef* bd) {
		return (((bd->GetCloakCost() < .1f)/* || (energyNet > bd->GetCloakCost())*/ || !isEnergyStalling)
			&& bd->IsAvailable(frame)
			&& (isActive || bd->IsAttrRare())
			&& terrainMgr->CanBeBuiltAt(bd, pos, range)
			&& isEnemyInArea(bd)
			&& !barbIsZeroPow(bd)  // batch14 [ZERO POWER]
			&& !(underThreat && bd->IsMobile() && (bd->IsBuilder() || !bd->IsAttacker()) && (workers >= 4)));  // [THREAT PROD] [THREAT FIX] no builders/unarmed units while overrun (keep at least 4 incl. commander)
	};

	const std::vector<float>& probs = GetFacTierProbs(facDef);
	auto getPriority = [](const bool isResponse) {
		return isResponse ? CRecruitTask::Priority::NORMAL : CRecruitTask::Priority::LOW;
	};

#ifdef FACTORY_CHOICE
	circuit->LOG("---- FACTORY AI = %i | %s | %s | tier%i ----", circuit->GetSkirmishAIId(), builder->GetCircuitDef()->GetDef()->GetName(), unitTypeDbg.c_str(), tierDbg);
#endif
	const bool barbAirEnd = circuit->GetEnemyManager()->IsAirEndgame();  // batch17o5b
	const bool barbDefOnly = !barbAirEnd && (builder->GetCircuitDef()->GetMobileId() < 0) && BarbAirDefend(circuit);
	if ((builder->GetCircuitDef()->GetMobileId() < 0) && (barbAirEnd || barbDefOnly)) {  // [AIR ENDGAME] air plant mix (+ batch17o5b defend)
		int nCon = 0, nFighter = 0, nBomber = 0, nScout = 0, nOther = 0;
		for (const auto& kv : circuit->GetTeamUnits()) {
			const CCircuitDef* cd = kv.second->GetCircuitDef();
			if (!cd->IsAbleToFly()) {
				continue;
			}
			if (cd->IsBuilder()) { ++nCon; } else if (cd->IsRoleScout()) { ++nScout; } else if (cd->IsRoleAA()) { ++nFighter; }
			else if (cd->IsRoleBomber()) { ++nBomber; } else { ++nOther; }
		}
		const int fighterTarget = barbDefOnly ? std::max(4, std::min(20, (int)(BarbAirSeenNow(circuit) / 150.f)))  // batch17o5b
				: barbStrikeMix ? std::max(3, std::min(10, (int)(economyMgr->GetAvgMetalIncome() / 40.f)))  // batch16h
				: std::max(6, std::min(40, (int)(economyMgr->GetAvgMetalIncome() / 10.f)));
		const bool barbBank = (economyMgr->GetMetalCur() >= 0.5f * economyMgr->GetMetalStore());  // batch17o5b: bombers need a bank
		std::vector<std::pair<CCircuitDef*, float>> picks;
		float total = 0.f;
		auto thrEnv = [](const char* k, float d) { const char* v = getenv(k); return (v != nullptr) ? (float)atof(v) : d; };  // batch17g [AIR THROTTLE]
		int airN = 0;
		const float airRet = BarbAirReturn(circuit, &airN);
		const float thrMin = thrEnv("BARB_THROTTLE_MIN", 0.f);
		const char* thrAI = getenv("BARB_THROTTLE_AI");  // batch17h: one side only; judge from >= BARB_THROTTLE_K recent sorties
		const bool airThr = (thrMin > 0.f) && (airN >= std::max(3, (int)thrEnv("BARB_THROTTLE_K", 5.f))) && (airRet < thrMin)
				&& ((thrAI == nullptr) || (atoi(thrAI) == circuit->GetSkirmishAIId()));
		const float airMul = airThr ? thrEnv("BARB_THROTTLE_MUL", 0.15f) : 1.f;
		static std::map<int, int> thrLog;
		int& tl = thrLog[circuit->GetSkirmishAIId()];
		if ((airThr ? 1 : 0) != tl) {
			tl = airThr ? 1 : 0;
			circuit->LOG("[AIR THROTTLE] ai=%d t=%d:%02d %s ret=%.0f n=%d min=%.0f bombers=%d", circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30,
					airThr ? "ON" : "OFF", airRet, airN, thrMin, nBomber);
		}
		for (CCircuitDef* bd : facDef.buildDefs) {
			if (!bd->IsAvailable(frame) || !terrainMgr->CanBeBuiltAt(bd, pos, range) || bd->IsRoleTrans()) {
				continue;
			}
			float wgt;
			if (bd->IsBuilder()) { wgt = (nCon < 2) ? 3.f : 0.f; }  // batch17o5c: was 4
			else if (bd->IsRoleScout()) { wgt = (nScout < 2) ? 0.6f : 0.f; }
			else if (barbStrikeMix) {  // batch16h [STRIKE MIX] gunships first, bombers next, a few fighters
				if (bd->IsRoleAA()) { wgt = (nFighter < fighterTarget) ? 1.f : 0.1f; }
				else if (bd->IsRoleBomber()) { wgt = 1.5f; }
				else { wgt = (bd->IsAttacker() && (bd->GetPower() > 0.f)) ? 3.f : 0.f; }
			}
			else if (bd->IsRoleAA()) { wgt = (nFighter < fighterTarget) ? 3.f : 0.6f; }
			else if (bd->IsRoleBomber()) { wgt = (nFighter * 2 >= fighterTarget) ? 3.f : 0.4f; }
			else { wgt = 0.3f; }
			if (bd->IsRoleBomber()) {  // batch17g [AIR THROTTLE]
				wgt *= airMul;
				if (!barbBank) {
					wgt *= 0.1f;  // batch17o5b
				}
			}
			if (!barbBank && !bd->IsBuilder() && !bd->IsRoleScout() && !(bd->IsRoleAA() && (nFighter < fighterTarget))) {
				wgt = 0.f;  // batch17o5c: no bank -> only fighters up to the target
			}
			if (barbDefOnly) {  // batch17o5b [AIR RESPONSE] defend: fighters, at most one scout, nothing else
				wgt = bd->IsRoleAA() ? ((nFighter < fighterTarget) ? 3.f : 0.f)  // batch17o5c: was 0.3 past the target
						: (bd->IsRoleScout() && !bd->IsBuilder()) ? ((nScout < 1) ? 0.4f : 0.f) : 0.f;
			}
			if (wgt > 0.f) {
				picks.push_back(std::make_pair(bd, wgt));
				total += wgt;
			}
		}
		static std::map<int, int> mixLog;  // test-only
		int& lm = mixLog[circuit->GetSkirmishAIId()];
		if (frame / (FRAMES_PER_SEC * 120) != lm) {
			lm = frame / (FRAMES_PER_SEC * 120);
			circuit->LOG("[AIR MIX LOG] ai=%d min=%d aircons=%d fighters=%d (target %d) bombers=%d scouts=%d other=%d strike=%d",
					circuit->GetSkirmishAIId(), frame / (FRAMES_PER_SEC * 60), nCon, nFighter, fighterTarget, nBomber, nScout, nOther,
					barbStrikeMix ? 1 : 0);  // batch16h
		}
		if (total <= 0.f) {
			return {-1};  // batch17o5c: nothing worth building -> the air plant waits instead of falling back to its list
		}
		if (total > 0.f) {
			float dice = (float)rand() / RAND_MAX * total;
			for (auto& pr : picks) {
				dice -= pr.second;
				if (dice < 0.f) {
					return {pr.first->GetId(), CRecruitTask::Priority::NORMAL};
				}
			}
			return {picks.back().first->GetId(), CRecruitTask::Priority::NORMAL};
		}
	}
	CCircuitDef* buildDef = nullptr;
	bool isResponse = false;
	{  // [HEAVY SHARE] batch18j2: weight of heavies in this factory's current mix
		float hw = 0.f, cw = 0.f;
		for (unsigned i = 0; (i < facDef.buildDefs.size()) && (i < probs.size()); ++i) {
			CCircuitDef* bd = facDef.buildDefs[i];
			if ((probs[i] <= 0.f) || !BarbIsHeavyCandidate(bd)) {
				continue;
			}
			cw += probs[i];
			if (bd->GetHealth() >= 900.f) {
				hw += probs[i];
			}
		}
		barbMixShort[circuit] = (cw <= 0.f) || (hw < BarbHvEnv("BARB_HEAVY_SHARE", 0.33f) * cw);
	}
	std::tie(buildDef, isResponse) = GetLastRequiredDef(it->first, probs, isAvailableDef);
	if ((buildDef != nullptr) && BarbHeavyShareDue(circuit) && BarbIsHeavyCandidate(buildDef)

		&& (buildDef->GetHealth() < 900.f))
	{
		buildDef = nullptr;  // [HEAVY SHARE] batch18j: a heavy is due - do not continue a light batch first
		isResponse = false;
	}

	if (barbStrikeMix && (buildDef != nullptr) && buildDef->IsRoleAA() && buildDef->IsAbleToFly()) {  // batch16g no fighter repeats
		buildDef = nullptr;
		isResponse = false;
	}
	if (BarbScoutBlocked(circuit, buildDef)) {  // [SCOUT QUOTA] no repeat batch of scouts past the quota
		buildDef = nullptr;
		isResponse = false;
	}
	if ((buildDef != nullptr) && isResponse) {
#ifdef FACTORY_CHOICE
		circuit->LOG("batch %s", buildDef->GetDef()->GetName());
#endif
		BarbScoutCount(circuit, buildDef);  // [SCOUT QUOTA]
		return {buildDef->GetId(), getPriority(isResponse)};
	}

	struct SCandidate {
		CCircuitDef* cdef;
		float weight;
		bool isResponse;
	};
	std::vector<SCandidate> candidates;
	candidates.reserve(facDef.buildDefs.size());

	CMilitaryManager* militaryMgr = circuit->GetMilitaryManager();
	const float maxCost = std::max(militaryMgr->GetArmyCost(), homeState.threat);  // [THREAT PROD] respond up to the threat
	float magnitude = 0.f;
	CCircuitDef* forcedScout = nullptr;  // [SCOUT QUOTA]
	CCircuitDef* cheapHeavy = nullptr;  // [HEAVY CORE] 1st heavy
	CCircuitDef* toughHeavy = nullptr;  // [HEAVY CORE] 2nd heavy
	const bool isHeavyWanted = BarbHeavyCoreWanted(circuit);  // [HEAVY CORE]
	const SFactoryDef::Tiers& barbTiers = [&]() -> const SFactoryDef::Tiers& {  // [HEAVY CORE] land/water/air mix in use
		const float enemyAir = BarbEnemyAirCost(circuit, circuit->GetEnemyManager()->GetEnemyCost(ROLE_TYPE(AIR)));  // [AIR FADE]
		const float allyAA = circuit->GetMilitaryManager()->GetRoleCost(ROLE_TYPE(AA)) * circuit->GetAllyTeam()->GetAliveSize();
		return (enemyAir > allyAA) ? facDef.airTiers : terrainMgr->IsWaterMap() ? facDef.waterTiers : facDef.landTiers;
	}();
	for (unsigned i = 0; i < facDef.buildDefs.size(); ++i) {
		CCircuitDef* bd = facDef.buildDefs[i];
		if (!isAvailableDef(bd)) {
#ifdef FACTORY_CHOICE
			std::string reason;
			if ((bd->GetCloakCost() > .1f)/* && (energyNet < bd->GetCloakCost())*/ && isEnergyStalling) {
				reason = "no energy";
			} else if (!bd->IsAvailable(frame)) {
				reason = "limit exceeded or frame < since";
			} else if (!isActive && !bd->IsAttrRare()) {
				reason = "non-rare from inactive factory";
			} else if (!terrainMgr->CanBeBuiltAt(bd, pos, range)) {
				reason = "can't build unit at unusable map position";
			} else if (!isEnemyInArea(bd)) {
				reason = "no enemies in related map area";
			}
			circuit->LOG("ignore %s | reason = %s", bd->GetDef()->GetName(), reason.c_str());
#endif
			continue;
		}

		if (BarbScoutBlocked(circuit, bd)) {  // [SCOUT QUOTA] quota used: its share goes to the other units
			continue;
		}
		if ((forcedScout == nullptr) && (probs[i] > 0.f) && BarbIsScout(bd) && BarbScoutQuotaOn(circuit)
			&& (frame < FRAMES_PER_SEC * 60 * 3))
		{
			forcedScout = bd;  // [SCOUT QUOTA] opening scouts come first
		}
		bool barbUsedHere = false;  // [HEAVY CORE] the mix builds it at some tier
		for (const auto& kv : barbTiers) {
			barbUsedHere |= (i < kv.second.size()) && (kv.second[i] >= 0.05f);
		}
		if (isHeavyWanted && barbUsedHere && BarbIsHeavyCandidate(bd) && (bd->GetHealth() >= 900.f)) {  // [HEAVY CORE]
			if ((toughHeavy == nullptr) || (bd->GetHealth() > toughHeavy->GetHealth())) {
				toughHeavy = bd;  // toughest
			}
			if ((cheapHeavy == nullptr) || (bd->GetCostM() < cheapHeavy->GetCostM())) {
				cheapHeavy = bd;  // cheapest tough unit
			}
		}
		if (probs[i] > 0.f) {
			// (probs[i] + response_weight) hints preferable buildDef within same role
			float prob = militaryMgr->RoleProbability(bd) * (probs[i] + reWeight);
			// NOTE: with probs=[n1, n2, n3, n4, n5]
			//       previous response system provided probs2=[0, res(n2), 0, 0, res(n5)]
			//       current is probs2=[n1, res(n2), n3, n4, res(n5)]
			bool isResp = (prob > 0.f) && (bd->GetCostM() <= maxCost);
			isResponse |= isResp;
			prob = isResp ? prob : probs[i];
			if (barbStrikeMix && bd->IsRoleAA() && bd->IsAbleToFly()) {  // batch16f/16g [STRIKE MIX] fighters 1/5, response too
				prob *= 0.2f;
			}
			candidates.push_back({bd, prob, isResp});
			magnitude += prob;
#ifdef FACTORY_CHOICE
			circuit->LOG("%s | %s | %f", isResp ? "response" : "regular", bd->GetDef()->GetName(), prob);
#endif
		}
	}

	if (forcedScout != nullptr) {  // [SCOUT QUOTA]
		SetLastRequiredDef(it->first, forcedScout, probs, false);
		BarbScoutCount(circuit, forcedScout);
		return {forcedScout->GetId(), getPriority(false)};
	}
	CCircuitDef* forcedHeavy = (barbHeaviesOrdered[circuit] == 0) ? cheapHeavy : toughHeavy;  // [HEAVY CORE]
	if (isHeavyWanted && (forcedHeavy != nullptr)) {  // [HEAVY CORE] after the scout: 2 heavies before the normal mix
		BarbHeavyCount(circuit, forcedHeavy);
		return {forcedHeavy->GetId(), getPriority(false)};
	}
	if ((buildDef != nullptr) && !isResponse) {
#ifdef FACTORY_CHOICE
		circuit->LOG("batch %s", buildDef->GetDef()->GetName());
#endif
		BarbScoutCount(circuit, buildDef);  // [SCOUT QUOTA]
		return {buildDef->GetId(), getPriority(isResponse)};
	}

	if (magnitude == 0.f) {  // workaround for disabled units
		if (!candidates.empty()) {
			buildDef = candidates[rand() % candidates.size()].cdef;
		}
	} else {
		float dice = (float)rand() / RAND_MAX * magnitude;
		for (const SCandidate& candy : candidates) {
			dice -= candy.weight;
			if (dice < 0.f) {
				buildDef = candy.cdef;
				isResponse = candy.isResponse;
				break;
			}
		}
	}

	BarbScoutCount(circuit, buildDef);  // [SCOUT QUOTA]
	SetLastRequiredDef(it->first, buildDef, probs, isResponse);
	if (barbStrikeMix && (buildDef != nullptr) && buildDef->IsRoleAA() && buildDef->IsAbleToFly()) {  // batch16g
		const int f = circuit->GetLastFrame();
		const std::string fn(buildDef->GetDef()->GetName());
		circuit->LOG("[STRIKE MIX] ai=%d t=%d:%02d fighter %s picked (response=%d)", circuit->GetSkirmishAIId(), f / 1800, f % 1800 / 30,
				fn.c_str(), isResponse ? 1 : 0);
	}
	if (buildDef != nullptr) {
#ifdef FACTORY_CHOICE
		circuit->LOG("choice = %s", buildDef->GetDef()->GetName());
#endif
		return {buildDef->GetId(), getPriority(isResponse)};
	}
	return {-1};
}

const std::vector<float>& CFactoryManager::GetFacTierProbs(const SFactoryDef& facDef) const
{
	CEconomyManager* economyMgr = circuit->GetEconomyManager();
	const float metalIncome = std::min(economyMgr->GetAvgMetalIncome(), economyMgr->GetAvgEnergyIncome()) * economyMgr->GetEcoFactor();
	const bool isWaterMap = circuit->GetTerrainManager()->IsWaterMap();
	const float enemyTotalAirCost = BarbEnemyAirCost(circuit, circuit->GetEnemyManager()->GetEnemyCost(ROLE_TYPE(AIR)));  // [AIR FADE]
	const float allyAACost = circuit->GetMilitaryManager()->GetRoleCost(ROLE_TYPE(AA)) * circuit->GetAllyTeam()->GetAliveSize();
	const bool isAir = enemyTotalAirCost > allyAACost;
	const SFactoryDef::Tiers& tiers = isAir ? facDef.airTiers : isWaterMap ? facDef.waterTiers : facDef.landTiers;
#ifdef FACTORY_CHOICE
	unitTypeDbg = isAir ? "air" : isWaterMap ? "water" : "land";
	tierDbg = 0;
#endif
	auto facIt = tiers.begin();
	if ((metalIncome >= facDef.incomes[facIt->first]) && !(facDef.isRequireEnergy && economyMgr->IsEnergyEmpty())) {
		while (facIt != tiers.end()) {
			if (metalIncome < facDef.incomes[facIt->first]) {
				break;
			}
			++facIt;
#ifdef FACTORY_CHOICE
			tierDbg++;
#endif
		}
		if (facIt == tiers.end()) {
			--facIt;
#ifdef FACTORY_CHOICE
			tierDbg--;
#endif
		}
	}
	return facIt->second;
}

CCircuitDef* CFactoryManager::GetFacRoleDef(CCircuitDef::RoleT role, const SFactoryDef& facDef) const
{
	const std::vector<float>& probs = GetFacTierProbs(facDef);

	static std::vector<std::pair<CCircuitDef*, float>> candidates;  // NOTE: micro-opt
//	candidates.reserve(facDef.buildDefs.size());

	const int frame = circuit->GetLastFrame();
	float magnitude = 0.f;
	for (unsigned i = 0; i < facDef.buildDefs.size(); ++i) {
		CCircuitDef* bd = facDef.buildDefs[i];
		if (((bd->GetMainRole() != role) && (circuit->GetBindedRole(bd->GetMainRole()) != role))
			|| !bd->IsAvailable(frame))  // builderT2 -> builder conversion
		{
			continue;
		}

		if (probs[i] > 0.f) {
			candidates.push_back(std::make_pair(bd, probs[i]));
			magnitude += probs[i];
		}
	}

	CCircuitDef* buildDef = nullptr;
	if (magnitude == 0.f) {  // workaround for disabled units
		// FIXME: for previous algo with probs[i]==0; never true with probs[i]>0
		if (!candidates.empty()) {
			buildDef = candidates[rand() % candidates.size()].first;
		}
	} else {
		float dice = (float)rand() / RAND_MAX * magnitude;
		for (auto& pair : candidates) {
			dice -= pair.second;
			if (dice < 0.f) {
				buildDef = pair.first;
				break;
			}
		}
	}
	candidates.clear();

	return buildDef;
}

} // namespace circuit
