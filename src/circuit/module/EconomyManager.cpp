/*
 * EconomyManager.cpp
 *
 *  Created on: Sep 5, 2014
 *      Author: rlcevg
 */

#include "module/EconomyManager.h"
#include <cstdlib>  // [REZ FIRST] getenv - REMOVE BEFORE UPSTREAM
#include <cmath>  // batch18g [CONV EARLY]

#include "module/BuilderManager.h"
#include "module/FactoryManager.h"
#include "module/MilitaryManager.h"
#include "scheduler/Scheduler.h"
#include "script/EconomyScript.h"
#include "setup/SetupManager.h"
#include "resource/MetalManager.h"
#include "resource/EnergyManager.h"
#include "resource/EnergyGrid.h"
#include "task/builder/FactoryTask.h"
#include "terrain/TerrainManager.h"
#include "CircuitAI.h"
#include <cstring>  // [PER-AI SWITCH]
#include <string>  // [PER-AI SWITCH]
#include "task/builder/CombatTask.h"  // [ECO RECOVER]
#include "map/MapManager.h"  // [ECO RECOVER]
#include "unit/enemy/EnemyUnit.h"  // [ECO RECOVER]
#include "unit/enemy/EnemyManager.h"  // [AIR ENDGAME]
#include "map/ThreatMap.h"  // batch18o [CONTEST ONE]

#include "util/GameAttribute.h"
#include "util/Utils.h"
#include "util/Profiler.h"
#include "json/json.h"

#include "spring/SpringCallback.h"
#include "spring/SpringMap.h"

#include "AISCommands.h"
#include "Resource.h"
#include "Economy.h"
#include "Feature.h"
#include "FeatureDef.h"
#include "Team.h"
#include "Log.h"

namespace circuit {

// batch18b [BOX] build-order drill: why extractor tasks are (not) made - REMOVE BEFORE UPSTREAM
struct SBarbBoMex {
	int calls = 0, cantQ = 0, stallE = 0, up = 0, maxHit = 0, canUp = 0, made = 0, none = 0;
	long pOpen = 0, pZone = 0, pRB = 0, pOk = 0;
	long pUnreach = 0, pUnsafe = 0, pBlocked = 0, hUnreach = 0, hUnsafe = 0, hBlocked = 0;  // batch18q
};

static std::map<int, SBarbBoMex> barbBoMex;
std::string BarbBoMexStats(int ai)
{
	SBarbBoMex& s = barbBoMex[ai];
	char buf[256];
	snprintf(buf, sizeof(buf), "calls=%d cantQ=%d stallE=%d up=%d maxHit=%d canUp=%d made=%d none=%d pOpen=%ld pZone=%ld pRB=%ld pOk=%ld"
			" pUnreach=%ld pUnsafe=%ld pBlocked=%ld hUnreach=%ld hUnsafe=%ld hBlocked=%ld",  // batch18q
			s.calls, s.cantQ, s.stallE, s.up, s.maxHit, s.canUp, s.made, s.none, s.pOpen, s.pZone, s.pRB, s.pOk,
			s.pUnreach, s.pUnsafe, s.pBlocked, s.hUnreach, s.hUnsafe, s.hBlocked);

	s = SBarbBoMex();
	return std::string(buf);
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

static float BarbEnvF(const char* name, float def)  // batch18g4 drill settings - REMOVE BEFORE UPSTREAM
{
	const char* v = getenv(name);
	return (v != nullptr) ? (float)atof(v) : def;
}

using namespace springai;

#define PYLON_RANGE		500.0f


const char* RES_NAME_METAL = "Metal";
const char* RES_NAME_ENERGY = "Energy";

// [BP TARGET] true while nanos owned + queued are below the income-based target (test switch: BARB_NO_BP_TARGET)
struct SBarbBp { int frame = -1000; int owned = 0; int target = 0; int logMin = -1; bool hasT2 = false;
	int waveFrame = -100000; int waveGoal = 0; int waveSize = 0; };  // [BP WAVE] state
static std::map<int, SBarbBp> barbBpCache;
static bool BarbBpHasT2Flag(CCircuitAI* circuit) { return barbBpCache[circuit->GetSkirmishAIId()].hasT2; }
bool BarbBpShort(CCircuitAI* circuit, int queued)
{
	SBarbBp& c = barbBpCache[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	if (frame - c.frame >= FRAMES_PER_SEC * 2) {
		c.frame = frame;
		c.owned = 0;
		bool hasT2 = false;  // [BP TARGET T2] full nano target only once a T2+ factory stands
		CFactoryManager* facMgr = circuit->GetFactoryManager();
		c.hasT2 = false;
		for (const auto& kv : circuit->GetTeamUnits()) {
			CCircuitDef* cd = kv.second->GetCircuitDef();
			if (cd->IsAssist()) {
				++c.owned;
			}
			if (!cd->IsMobile() && (facMgr->GetFactoryDef(cd) != nullptr) && !facMgr->IsT1Factory(cd)) {
				hasT2 = true;
				c.hasT2 = true;
			}
		}
		if (c.waveGoal > 0) {  // [BP WAVE] report how long the farm took
			const bool done = (c.owned >= c.waveGoal);
			if (done || (frame - c.waveFrame > FRAMES_PER_SEC * 240)) {
				circuit->LOG("[BP WAVE DONE] ai=%d min=%d size=%d secs=%d owned=%d goal=%d %s", circuit->GetSkirmishAIId(),
						frame / (FRAMES_PER_SEC * 60), c.waveSize, (frame - c.waveFrame) / FRAMES_PER_SEC, c.owned, c.waveGoal,
						done ? "done" : "timeout");  // test-only
				c.waveGoal = 0;
			}
		}
		CEconomyManager* eco = circuit->GetEconomyManager();
		const bool on = (frame >= FRAMES_PER_SEC * 360) && !eco->IsEnergyStalling() && !BarbOff(circuit, "BARB_NO_BP_TARGET");
		c.target = on ? std::min(50, (int)(eco->GetAvgMetalIncome() * (hasT2 ? 0.2f : 0.1f))) : 0;
		if (on && (frame / (FRAMES_PER_SEC * 60) != c.logMin)) {
			c.logMin = frame / (FRAMES_PER_SEC * 60);
			circuit->LOG("[BP TARGET LOG] ai=%d min=%d income=%.0f target=%d owned=%d queued=%d", circuit->GetSkirmishAIId(),
					c.logMin, eco->GetAvgMetalIncome(), c.target, c.owned, queued);  // test-only
		}
	}
	return c.owned + queued < c.target;
}
// [BP TARGET T2 FIRST] owns a T2+ factory (refreshed by BarbBpShort)
static bool BarbHasT2(CCircuitAI* circuit)
{
	BarbBpShort(circuit, 0);
	return BarbBpHasT2Flag(circuit);
}

CEconomyManager::CEconomyManager(CCircuitAI* circuit)
		: IModule(circuit, new CEconomyScript(circuit->GetScriptManager(), this))
		, energyGrid(nullptr)
		, pylonDef(nullptr)
		, mexCount(0)
		, indexRes(0)
		, metalProduced(.0f)
		, metalUsed(.0f)
		, isMetalEmpty(false)
		, isMetalFull(false)
		, isEnergyStalling(false)
		, isEnergyEmpty(false)
		, isEnergyFull(false)
		, isEnergyRequired(false)
		, reclConvertEff(2.f)
		, reclEnergyEff(20.f)
		, startMexTravel(10.f)
		, metal(SResourceInfo {-1, .0f, .0f, .0f, .0f})
		, energy(SResourceInfo {-1, .0f, .0f, .0f, .0f})
		, metalPullCorFrame(-1)
		, metalPullCor(.0f)
		, energyPullCorFrame(-1)
		, energyPullCor(.0f)
		, airpadCount(0)
		, factoryTask(nullptr)
{
	metalRes = circuit->GetCallback()->GetResourceByName(RES_NAME_METAL);
	energyRes = circuit->GetCallback()->GetResourceByName(RES_NAME_ENERGY);
	economy = circuit->GetCallback()->GetEconomy();

	metalIncomes.resize(INCOME_SAMPLES, 1.0f);  // Init metal income
	energyIncomes.resize(INCOME_SAMPLES, 2.0f);  // Init energy income

	// TODO: Use A* ai planning... or sth... STRIPS https://ru.wikipedia.org/wiki/STRIPS
	//       https://ru.wikipedia.org/wiki/Марковский_процесс_принятия_решений

	circuit->GetScheduler()->RunOnInit(CScheduler::GameJob(&CEconomyManager::Init, this));
}

CEconomyManager::~CEconomyManager()
{
	delete metalRes;
	delete energyRes;
	delete economy;

	delete factoryTask;
}

void CEconomyManager::InitHandlers()
{
	/*
	 * resources
	 */
	auto energyFinishedHandler = [this](CCircuitUnit* unit) {
		const SEnergyExt* energyExt = energyDefs.GetAvailInfo(unit->GetCircuitDef());
		if (energyExt == nullptr) {
			return;
		}
		const float income = energyExt->make;
		for (int i = 0; i < INCOME_SAMPLES; ++i) {
			energyIncomes[i] += income;
		}
		energy.income += income;
		ReclaimOldEnergy(energyExt);

		UnitAdded(unit, UseAs::ENERGY);
	};
	auto energyDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		UnitRemoved(unit, UseAs::ENERGY);
	};
	auto geoFinishedHandler = [this](CCircuitUnit* unit) {
		const SGeoExt* geoExt = geoDefs.GetAvailInfo(unit->GetCircuitDef());
		if (geoExt != nullptr) {
			const float income = geoExt->make;
			for (int i = 0; i < INCOME_SAMPLES; ++i) {
				energyIncomes[i] += income;
			}
			energy.income += income;
		}

		UnitAdded(unit, UseAs::GEO);
	};
	auto geoDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		UnitRemoved(unit, UseAs::GEO);
	};
	auto mexFinishedHandler = [this](CCircuitUnit* unit) {
//		const float income = unit->GetUnit()->GetRulesParamFloat("mexIncome", 0.f);
		CMetalManager* metalMgr = this->circuit->GetMetalManager();
		int index = metalMgr->FindNearestSpot(unit->GetPos(this->circuit->GetLastFrame()));
		if (index < 0) {
			return;
		}
		const float income = metalMgr->GetSpots()[index].income * unit->GetCircuitDef()->GetExtractsM();
		for (int i = 0; i < INCOME_SAMPLES; ++i) {
			metalIncomes[i] += income;
		}
		metal.income += income;

		UnitAdded(unit, UseAs::MEX);
	};
	auto mexDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		UnitRemoved(unit, UseAs::MEX);
	};
	auto convertFinishedHandler = [this](CCircuitUnit* unit) {
		const SConvertExt* convertExt = convertDefs.GetAvailInfo(unit->GetCircuitDef());
		if (convertExt == nullptr) {
			return;
		}
		ReclaimOldConvert(convertExt);

		UnitAdded(unit, UseAs::CONVERT);
	};
	auto convertDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		UnitRemoved(unit, UseAs::CONVERT);
	};
	auto storeFinishedHandler = [this](CCircuitUnit* unit) {
		UnitAdded(unit, UseAs::STORE);
	};
	auto storeDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		UnitRemoved(unit, UseAs::STORE);
	};

	/*
	 * morph & plop
	 */
	auto comFinishedHandler = [this](CCircuitUnit* unit) {
		AddMorphee(unit);
		CSetupManager* setupMgr = this->circuit->GetSetupManager();
		if (setupMgr->GetCommander() == nullptr) {
			setupMgr->SetCommander(unit);
		}

		ICoreUnit::Id unitId = unit->GetId();
		this->circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([this, unitId]() {
			CCircuitUnit* unit = this->circuit->GetTeamUnit(unitId);
			if (unit == nullptr) {
				return;
			}
			int frame = this->circuit->GetLastFrame();
			bool isStart = (frame < FRAMES_PER_SEC * 10);
			AIFloat3 buildPos = -RgtVector;
			if (unit->GetUnit()->GetRulesParamFloat("facplop", 0) == 1) {
				// TODO: check factory's customparam ploppable=1
				const AIFloat3& pos = unit->GetPos(frame);
				CCircuitDef* facDef = this->circuit->GetFactoryManager()->GetFactoryToBuild(pos, isStart);
				if (facDef != nullptr) {
					// Enqueue factory
					CTerrainManager* terrainMgr = this->circuit->GetTerrainManager();
					const float range = std::max(facDef->GetDef()->GetXSize(), facDef->GetDef()->GetZSize())
							* SQUARE_SIZE / 2 * 1.4f + unit->GetCircuitDef()->GetRadius();
					buildPos = terrainMgr->ShiftPos(facDef, pos, range, true);
					CBuilderManager* builderMgr = this->circuit->GetBuilderManager();
					IBuilderTask* task = builderMgr->Enqueue(TaskB::Factory(IBuilderTask::Priority::NOW,
							facDef, buildPos, nullptr, SQUARE_SIZE, true, true, 0));
					builderMgr->AssignTask(unit, task);
				}
			}

			if (!isStart) {
				return;
			}
			int morphFrame = this->circuit->GetSetupManager()->GetMorphFrame(unit->GetCircuitDef());
			if (morphFrame >= 0) {
				this->circuit->GetScheduler()->RunJobAt(CScheduler::GameJob([this, unitId]() {
					// Force commander level 0 to morph
					CCircuitUnit* unit = this->circuit->GetTeamUnit(unitId);
					if ((unit != nullptr)
						&& (unit->GetTask()->GetType() != IUnitTask::Type::PLAYER))
					{
						const std::map<std::string, std::string>& customParams = unit->GetCircuitDef()->GetDef()->GetCustomParams();
						auto it = customParams.find("level");
						if ((it != customParams.end()) && (utils::string_to_int(it->second) <= 1)) {
							unit->Upgrade();  // Morph();
						}
					}
				}), morphFrame);
			}
		}), FRAMES_PER_SEC);
	};
	auto comDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		RemoveMorphee(unit);

		CSetupManager* setupMgr = this->circuit->GetSetupManager();
		CCircuitUnit* commander = setupMgr->GetCommander();
		if (commander == unit) {
			setupMgr->SetCommander(nullptr);
		}
	};

	/*
	 * Airpad counter
	 */
	auto airpadCreatedHandler = [this](CCircuitUnit* unit, CCircuitUnit* builder) {
		++airpadCount;
	};
	auto airpadFinishedHandler = [this](CCircuitUnit* unit) {
		UnitAdded(unit, UseAs::AIRPAD);
	};
	auto airpadDestroyedHandler = [this](CCircuitUnit* unit, CEnemyInfo* attacker) {
		--airpadCount;

		UnitRemoved(unit, UseAs::AIRPAD);
	};

	float minEInc;
	ReadConfig(minEInc);

	float maxAreaDivCost = .0f;
	const float avgWind = (circuit->GetMap()->GetMaxWind() + circuit->GetMap()->GetMinWind()) * 0.5f;

	for (CCircuitDef& cdef : circuit->GetCircuitDefs()) {
		const std::map<std::string, std::string>& customParams = cdef.GetDef()->GetCustomParams();

		if (!cdef.IsMobile()) {
			// FIXME: Either assign score to different types of structure category,
			//        and assign to single category based on largest score;
			//        Or have a list of handlers instead of single handler per event.
			//        Issue: armfus is energy and e-store.
			bool isCategoryAssigned = false;

			// pylon
			auto it = customParams.find("pylonrange");
			if (it != customParams.end()) {
				const float range = utils::string_to_float(it->second);
				float areaDivCost = M_PI * SQUARE(range) / cdef.GetCostM();
				if (maxAreaDivCost < areaDivCost) {
					maxAreaDivCost = areaDivCost;
					pylonDef = &cdef;  // armestor
					pylonRange = range;
					// Is it cdef.IncPurpose(); ?
				}
			}

			// mex
			// BA: float metalConverts = unitDef->GetMakesResource(metalRes);
			//     float metalExtracts = unitDef->GetExtractsResource(metalRes);
			//     float netMetal = unitDef->GetResourceMake(metalRes) - unitDef->GetUpkeep(metalRes);
			// FIXME: BA
//			if (((it = customParams.find("ismex")) != customParams.end()) && (utils::string_to_int(it->second) == 1)) {
//				finishedHandler[cdef.GetId()] = mexFinishedHandler;
//				mexDef = &cdef;  // cormex
//				cdef.SetIsMex(true);
//			}
			// FIXME: BA
			if (cdef.GetExtractsM() > 0.f) {
				finishedHandler[cdef.GetId()] = mexFinishedHandler;
				destroyedHandler[cdef.GetId()] = mexDestroyedHandler;
				metalDefs.AddDef(&cdef);
				cdef.SetIsMex(true);
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
				continue;  // NOTE: won't deal with spot requirement if considered as anything else.
			}

			// energy
			// BA: float netEnergy = unitDef->GetResourceMake(energyRes) - unitDef->GetUpkeep(energyRes);
			cdef.SetIsWind(cdef.GetDef()->GetWindResourceGenerator(energyRes) > minEInc);
			it = customParams.find("income_energy");
			if (((it != customParams.end()) && (utils::string_to_float(it->second) > minEInc))
				|| (cdef.GetDef()->GetResourceMake(energyRes) - cdef.GetUpkeepE() > minEInc)
				|| (cdef.IsWind() && (avgWind > minEInc))
				|| (cdef.GetDef()->GetTidalResourceGenerator(energyRes) * circuit->GetMap()->GetTidalStrength() > minEInc))
			{
				if (cdef.GetDef()->IsNeedGeo()) {
					finishedHandler[cdef.GetId()] = geoFinishedHandler;
					destroyedHandler[cdef.GetId()] = geoDestroyedHandler;
					geoDefs.AddDef(&cdef);
				} else {
					finishedHandler[cdef.GetId()] = energyFinishedHandler;
					destroyedHandler[cdef.GetId()] = energyDestroyedHandler;
					energyDefs.AddDef(&cdef);
				}
				isCategoryAssigned = true;
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}

			// energy=>metal converter
			if (((it = customParams.find("energyconv_capacity")) != customParams.end()) && (utils::string_to_float(it->second) > 0.f)
				&& ((it = customParams.find("energyconv_efficiency")) != customParams.end()) && (utils::string_to_float(it->second) > 0.f))
			{
				if (!isCategoryAssigned) {
					finishedHandler[cdef.GetId()] = convertFinishedHandler;
					destroyedHandler[cdef.GetId()] = convertDestroyedHandler;
					convertDefs.AddDef(&cdef);
					isCategoryAssigned = true;
				}
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}

			// storage
			// NOTE: have to manually filter spot units, as mex placement rules are re-defined in game and break in-engine validation
			if ((cdef.GetDef()->GetStorage(metalRes) >= 1000.f)/* && !cdef.IsMex()*/) {
				if (!isCategoryAssigned) {
					finishedHandler[cdef.GetId()] = storeFinishedHandler;
					destroyedHandler[cdef.GetId()] = storeDestroyedHandler;
					storeMDefs.AddDef(&cdef);
					isCategoryAssigned = true;
				}
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}
			if ((cdef.GetDef()->GetStorage(energyRes) > 1000.f) && !cdef.GetDef()->IsNeedGeo()) {
				if (!isCategoryAssigned) {
					finishedHandler[cdef.GetId()] = storeFinishedHandler;
					destroyedHandler[cdef.GetId()] = storeDestroyedHandler;
					storeEDefs.AddDef(&cdef);
					isCategoryAssigned = true;
				}
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}

			if (customParams.find("isairbase") != customParams.end()) {
				if (!isCategoryAssigned) {
					createdHandler[cdef.GetId()] = airpadCreatedHandler;
					finishedHandler[cdef.GetId()] = airpadFinishedHandler;
					destroyedHandler[cdef.GetId()] = airpadDestroyedHandler;
					airpadDefs.AddDef(&cdef);
					isCategoryAssigned = true;
				}
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}

			if ((cdef.GetDef()->GetResourceMake(metalRes) - cdef.GetUpkeepM() > 0.f)
				|| cdef.GetDef()->IsBuilder())
			{
				IncPurpose(cdef.GetId());  // avoid reclaiming of multi-purpose old converter/energy
			}

		} else {

			// commander
			if (cdef.IsRoleComm()) {
				finishedHandler[cdef.GetId()] = comFinishedHandler;
				destroyedHandler[cdef.GetId()] = comDestroyedHandler;
			}

			for (const SSideInfo& sideInfo : sideInfos) {
				if (cdef.CanBuild(sideInfo.defaultDef)) {
					defaultDefs[cdef.GetId()] = sideInfo.defaultDef;
				}
			}
		}
	}

	// FIXME: BA
	for (SSideInfo& sideInfo : sideInfos) {
		if (sideInfo.mexDef == nullptr) {
			sideInfo.mexDef = sideInfo.defaultDef;
		}
		if (sideInfo.geoDef == nullptr) {
			sideInfo.geoDef = sideInfo.defaultDef;
		}
	}
	if (pylonDef == nullptr) {
		pylonDef = sideInfos[0].defaultDef;
		pylonRange = PYLON_RANGE;
	}
	// FIXME: BA
}

void CEconomyManager::ReadConfig(float& outMinEInc)
{
	const Json::Value& root = circuit->GetSetupManager()->GetConfig();
	const std::string& cfgName = circuit->GetSetupManager()->GetConfigName();
	const Json::Value& econ = root["economy"];
	ecoStep = econ.get("eps_step", 0.25f).asFloat();
	ecoFactor = (circuit->GetAllyTeam()->GetSize() - 1.0f) * ecoStep + 1.0f;
	metalMod = (1.f - econ.get("excess", -1.f).asFloat());
	numMexUp = econ.get("mex_up", 2).asUInt();

	{
		const Json::Value& bd = econ["build_delay"];
		float value = bd[0].get((unsigned)0, -1.f).asFloat();
		bdInfo.startDelay = (value > 0.f) ? (value * FRAMES_PER_SEC) : 0;
		bdInfo.startFrame = bd[0].get((unsigned)1, 0).asInt() * FRAMES_PER_SEC;
		value = bd[1].get((unsigned)0, -1.f).asFloat();
		bdInfo.endDelay = (value > 0.f) ? (value * FRAMES_PER_SEC) : 0;
		bdInfo.endFrame = bd[1].get((unsigned)1, 0).asInt() * FRAMES_PER_SEC;
		bdInfo.fraction = (bdInfo.endFrame != bdInfo.startFrame)
				? float(bdInfo.endDelay - bdInfo.startDelay) / (bdInfo.endFrame - bdInfo.startFrame)
				: 0.f;
		buildDelay = bdInfo.startDelay;
	}

	const Json::Value& energy = econ["energy"];
	{
		const Json::Value& factor = energy["factor"];
		efInfo.startFactor = factor[0].get((unsigned)0, 0.5f).asFloat();
		efInfo.startFrame = factor[0].get((unsigned)1, 300 ).asInt() * FRAMES_PER_SEC;
		efInfo.endFactor = factor[1].get((unsigned)0, 2.0f).asFloat();
		efInfo.endFrame = factor[1].get((unsigned)1, 3600).asInt() * FRAMES_PER_SEC;
		efInfo.fraction = (efInfo.endFrame != efInfo.startFrame)
				? (efInfo.endFactor - efInfo.startFactor) / (efInfo.endFrame - efInfo.startFrame)
				: 0.f;
		energyFactor = efInfo.startFactor;
	}

	outMinEInc = energy.get("min_income", 5.f).asFloat();
	costRatio = energy.get("cost_ratio", 0.05f).asFloat();
	ecoEMRatio = energy.get("em_ratio", 0.08f).asFloat();
	clusterRange = econ.get("cluster_range", 950.f).asFloat();
	pylonLinkInc = energy.get("link_inc", 16.0f).asFloat();

	std::string type = circuit->GetTerrainManager()->IsWaterMap() ? "water" : "land";
	const Json::Value& surf = energy[type];
	for (const std::string& engy : surf.getMemberNames()) {
		CCircuitDef* cdef = circuit->GetCircuitDef(engy.c_str());
		if (cdef == nullptr) {
			circuit->LOG("CONFIG %s: has unknown UnitDef '%s'", cfgName.c_str(), engy.c_str());
			continue;
		}
		const Json::Value& surfEngy = surf[engy];
		const int min = surfEngy[0].asInt();
		const int max = surfEngy.get(1, min).asInt();
		SEnergyCond cond;
		cond.limit = min + rand() % (max - min + 1);
		cond.metalIncome = surfEngy.get(2, -1.f).asFloat();
		cond.energyIncome = surfEngy.get(3, -1.f).asFloat();
		cond.score = surfEngy.get(4, -1.f).asFloat();
		engyLimits[cdef] = cond;
	}

	CMaskHandler& sideMasker = circuit->GetGameAttribute()->GetSideMasker();
	sideInfos.resize(sideMasker.GetMasks().size());
	const Json::Value& mex = econ["mex"];
	const Json::Value& geo = econ["geo"];
	const Json::Value& deflt = econ["default"];
	for (const auto& kv : sideMasker.GetMasks()) {
		SSideInfo& sideInfo = sideInfos[kv.second.type];

		// Mex
		const char* name = mex[kv.first].asCString();
		CCircuitDef* cdef = circuit->GetCircuitDef(name);
		if (cdef != nullptr) {
			sideInfo.mexDef = cdef;
		} else {
			circuit->LOG("CONFIG %s: has unknown mexDef '%s'", cfgName.c_str(), name);
		}

		// Geo
		name = geo[kv.first].asCString();
		cdef = circuit->GetCircuitDef(name);
		if (cdef != nullptr) {
			sideInfo.geoDef = cdef;
		} else {
			circuit->LOG("CONFIG %s: has unknown geoDef '%s'", cfgName.c_str(), name);
		}

		// Default
		// NOTE: Must have
		sideInfo.defaultDef = circuit->GetCircuitDef(deflt[kv.first].asCString());
		if (sideInfo.defaultDef == nullptr) {
			throw CException("economy.default");
		}
	}
}

void CEconomyManager::InitEconomyScores()
{
	std::vector<CCircuitDef*> builders;
	for (CCircuitDef& cdef : circuit->GetCircuitDefs()) {
		if (cdef.IsBuilder()) {
			builders.push_back(&cdef);
		}
	}

	metalDefs.Init(builders, [this](CCircuitDef* cdef, SMetalExt& data) -> float {
//		data.speed = cdef->GetExtractsM();
//		return data.speed * 1e+6f - cdef->GetCostM();
		return 1.f / cdef->GetCostM();
	});
	convertDefs.Init(builders, [this](CCircuitDef* cdef, SConvertExt& data) -> float {
		// old engine way: cdef->GetDef()->GetMakesResource(metalRes)
		auto customParams = cdef->GetDef()->GetCustomParams();
		const float ratio = utils::string_to_float(customParams.find("energyconv_efficiency")->second);  // validated on init
		data.energyUse = utils::string_to_float(customParams.find("energyconv_capacity")->second);  // validated on init
		data.make = data.energyUse * ratio;
		data.isOld = false;
		return data.make;
	});

	energyDefs.Init(builders, [this](CCircuitDef* cdef, SEnergyExt& data) -> float {
		auto customParams = cdef->GetDef()->GetCustomParams();
		auto it = customParams.find("income_energy");
		data.make = (it != customParams.end())
				? utils::string_to_float(it->second)
				: cdef->GetDef()->GetResourceMake(energyRes) - cdef->GetUpkeepE() - cdef->GetCloakCost();
		if (data.make < 1) {
			data.make = cdef->GetDef()->GetWindResourceGenerator(energyRes);
			if (data.make < 1) {
				data.make = cdef->GetDef()->GetTidalResourceGenerator(energyRes) * circuit->GetMap()->GetTidalStrength();
			} else {
				float avgWind = (circuit->GetMap()->GetMaxWind() + circuit->GetMap()->GetMinWind()) * 0.5f;
				data.make = std::min(avgWind, data.make);
			}
		}

		auto lit = engyLimits.find(cdef);
		if (lit != engyLimits.end()) {
			data.cond = lit->second;
		}
		if (data.cond.score < .0f) {
			// TODO: Instead of plain sizeX, sizeZ use AI's yardmap size
			data.cond.score = SQUARE(data.make) / ((cdef->GetCostM()/* + cdef->GetCostE() * 0.05f*/) * cdef->GetDef()->GetXSize() * cdef->GetDef()->GetZSize());
		}
		if (data.cond.metalIncome < 0.f) {
			// TODO: Select proper scale/quadratic function (x*x) and smoothing coefficient (8).
			//       МЕТОД НАИМЕНЬШИХ КВАДРАТОВ ! (income|buildPower, make/cost) - points
			//       solar       geothermal    fusion         singu           ...
			//       (10, 2/70), (15, 25/500), (20, 35/1000), (30, 225/4000), ...
			data.cond.metalIncome = sqrtf(cdef->GetCostM() * 16.0f / MAX_BUILD_SEC);
		}
		if (data.cond.energyIncome < 0.f) {
			data.cond.energyIncome = cdef->GetCostE() * costRatio;
		}

		data.isOld = false;

		return data.cond.score;
	});
	geoDefs.Init(builders, [this](CCircuitDef* cdef, SGeoExt& data) -> float {
		data.make = cdef->GetDef()->GetResourceMake(energyRes) - cdef->GetUpkeepE() - cdef->GetCloakCost();
		return data.make / cdef->GetCostM();
	});

	auto scoreFunc = [](CCircuitDef* cdef, const SStoreExt& data) {
		return data.storage / cdef->GetCostM();
	};
	storeMDefs.Init(builders, [this, scoreFunc](CCircuitDef* cdef, SStoreExt& data) -> float {
		data.storage = cdef->GetDef()->GetStorage(metalRes);
		return scoreFunc(cdef, data);
	});
	storeEDefs.Init(builders, [this, scoreFunc](CCircuitDef* cdef, SStoreExt& data) -> float {
		data.storage = cdef->GetDef()->GetStorage(energyRes);
		return scoreFunc(cdef, data);
	});

	airpadDefs.Init(builders, [](CCircuitDef* cdef, SAirpadExt& data) -> float {
		return cdef->GetBuildSpeed() / cdef->GetCostM();
	});
	assistDefs.Init(builders, [](CCircuitDef* cdef, SAssistExt& data) -> float {
		return cdef->GetBuildSpeed() / cdef->GetCostM();
	});
	factoryDefs.Init(builders, [](CCircuitDef* cdef, SFactoryExt& data) -> float {
		// FIXME: Factory sorting is not used anywhere, hence placeholder:
		return cdef->GetBuildSpeed() / cdef->GetCostM();
	});
}

void CEconomyManager::Init()
{
	energyGrid = circuit->GetAllyTeam()->GetEnergyGrid().get();

	const size_t clSize = circuit->GetMetalManager()->GetClusters().size();
	clusterInfos.resize(clSize, {nullptr, -FRAMES_PER_SEC});
	const size_t spSize = circuit->GetMetalManager()->GetSpots().size();
	mexSpots.resize(spSize, {true, false});
	geoSpots.resize(circuit->GetEnergyManager()->GetSpots().size(), {true, false});

	const Json::Value& econ = circuit->GetSetupManager()->GetConfig()["economy"];
	const Json::Value& mexCap = econ["mex_max"];
	const float mm = mexCap.get((unsigned)0, 2.f).asFloat();
	mexMax = (mm < 1.f) ? decltype(mexMax)(mm * spSize) : std::numeric_limits<decltype(mexMax)>::max();
	isAllyMexMax = mexCap.get((unsigned)1, true).asBool();

	const Json::Value& pull = econ["ms_pull"];
	mspInfos.resize(pull.size());
	mspInfos.push_back(SPullMtoS {
		.pull = pull[0].get((unsigned)0, 1.0f).asFloat(),
		.mex = (int)(pull[0].get((unsigned)1, 0.0f).asFloat() * spSize),
		.fraction = 0.f
	});
	for (unsigned i = 1; i < pull.size(); ++i) {
		SPullMtoS mspInfoEnd;
		mspInfoEnd.pull = pull[i].get((unsigned)0, 0.25f).asFloat();
		mspInfoEnd.mex = pull[i].get((unsigned)1, 0.75f).asFloat() * spSize;
		mspInfoEnd.fraction = 0.f;
		mspInfos.push_back(mspInfoEnd);
		SPullMtoS& mspInfoBegin = mspInfos[i - 1];
		mspInfoBegin.fraction = (mspInfoEnd.mex != mspInfoBegin.mex)
				? (mspInfoEnd.pull - mspInfoBegin.pull) / (mspInfoEnd.mex - mspInfoBegin.mex)
				: 0.f;
	}
	std::sort(mspInfos.begin(), mspInfos.end());
	pullMtoS = mspInfos.front().pull;

	CSetupManager::StartFunc subinit = [this](const AIFloat3& pos) {
		metalProduced = GetMetalCur() * metalMod;

		CSetupManager* setupMgr = circuit->GetSetupManager();
		if (setupMgr->GetCommander() == nullptr) {
			for (const auto& kv : circuit->GetTeamUnits()) {
				if (kv.second->GetCircuitDef()->IsRoleComm()) {
					setupMgr->SetCommander(kv.second);
					break;
				}
			}
		}

		CScheduler* scheduler = circuit->GetScheduler().get();
		CAllyTeam* allyTeam = circuit->GetAllyTeam();
		if (circuit->IsCommMerge() && !circuit->IsSavegame()) {
			allyTeam->ResetStartOnce();  // for the case when game ignores AI start positions
			const int spotId = circuit->GetMetalManager()->FindNearestSpot(pos);
			const int clusterId = (spotId < 0) ? -1 : circuit->GetMetalManager()->GetCluster(spotId);
			int ownerId = allyTeam->GetClusterTeam(clusterId).teamId;
			if (ownerId < 0) {
				allyTeam->OccupyCluster(clusterId, circuit->GetTeamId());
			} else if (ownerId != circuit->GetTeamId()) {
				circuit->Resign(ownerId);
				return;
			}

			CCircuitUnit* commander = setupMgr->GetCommander();
			if (commander == nullptr) {
				commander = circuit->GetTeamUnits().begin()->second;
			}
			ownerId = allyTeam->GetAreaTeam(commander->GetArea()).teamId;
			if (ownerId < 0) {
				allyTeam->OccupyArea(commander->GetArea(), circuit->GetTeamId());
//			} else if (ownerId != circuit->GetTeamId()) {
//				circuit->Resign(ownerId);
//				return;
			}
		}

		scheduler->RunJobAfter(CScheduler::GameJob([this]() {
			ecoFactor = (circuit->GetAllyTeam()->GetAliveSize() - 1.0f) * ecoStep + 1.0f;
		}), FRAMES_PER_SEC * 10);

		const int interval = allyTeam->GetSize() * FRAMES_PER_SEC;
		startFactory = CScheduler::GameJob(&CEconomyManager::StartFactoryJob, this);
		scheduler->RunJobEvery(startFactory, 1, circuit->GetSkirmishAIId() + 0 + 5 * FRAMES_PER_SEC);
		scheduler->RunJobEvery(CScheduler::GameJob(&CEconomyManager::UpdateStorageTasks, this),
								interval, circuit->GetSkirmishAIId() + 1 + interval / 2 + 30 * FRAMES_PER_SEC);

		scheduler->RunJobEvery(CScheduler::GameJob(&CEconomyManager::UpdateEconomy, this),
								TEAM_SLOWUPDATE_RATE, circuit->GetSkirmishAIId());
	};

	circuit->GetSetupManager()->ExecOnFindStart(subinit);
}

int CEconomyManager::UnitCreated(CCircuitUnit* unit, CCircuitUnit* builder)
{
	auto search = createdHandler.find(unit->GetCircuitDef()->GetId());
	if (search != createdHandler.end()) {
		search->second(unit, builder);
	}

	return 0; //signaling: OK
}

int CEconomyManager::UnitFinished(CCircuitUnit* unit)
{
	auto search = finishedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != finishedHandler.end()) {
		search->second(unit);
	}

	return 0; //signaling: OK
}

int CEconomyManager::UnitDamaged(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	// NOTE: If more actions should be done then consider moving into damagedHandler
	if (unit->IsMorphing() && (unit->GetUnit()->GetHealth() < unit->GetUnit()->GetMaxHealth() * 0.5f)) {
		unit->StopUpgrade();  // StopMorph();
		AddMorphee(unit);
	}

	return 0; //signaling: OK
}

int CEconomyManager::UnitDestroyed(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	auto search = destroyedHandler.find(unit->GetCircuitDef()->GetId());
	if (search != destroyedHandler.end()) {
		search->second(unit, attacker);
	}

	return 0; //signaling: OK
}

float CEconomyManager::GetMetalMake(CCircuitDef* cdef) const
{
	if (cdef->IsMex()) {
		return circuit->GetMetalManager()->GetSpotAvgIncome() * cdef->GetExtractsM();
	}
	const SConvertExt* convertExt = convertDefs.GetAvailInfo(cdef);
	return (convertExt == nullptr) ? 0.f : convertExt->make;
}

float CEconomyManager::GetEnergyMake(CCircuitDef* cdef) const
{
	if (cdef->GetDef()->IsNeedGeo()) {
		const SGeoExt* geoExt = geoDefs.GetAvailInfo(cdef);
		return (geoExt == nullptr) ? 0.f : geoExt->make;
	}
	const SEnergyExt* energyExt = energyDefs.GetAvailInfo(cdef);
	return (energyExt == nullptr) ? 0.f : energyExt->make;
}

CCircuitDef* CEconomyManager::GetLowEnergy(const AIFloat3& pos, float& outMake, const CCircuitUnit* builder) const
{
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const int frame = circuit->GetLastFrame();
	return energyDefs.GetWorstDef([frame, builder, terrainMgr, &pos, &outMake](CCircuitDef* cdef, const SEnergyExt& data) {
		if (!data.isOld && cdef->IsAvailable(frame)
			&& ((builder == nullptr) || builder->GetCircuitDef()->CanBuild(cdef))
			&& terrainMgr->CanBeBuiltAtSafe(cdef, pos))
		{
			outMake = data.make;
			return true;
		}
		return false;
	});
}

void CEconomyManager::AddEconomyDefs(const std::set<CCircuitDef*>& buildDefs)
{
	metalDefs.AddDefs(buildDefs);
	convertDefs.AddDefs(buildDefs);
	energyDefs.AddDefs(buildDefs);
	geoDefs.AddDefs(buildDefs);
	storeMDefs.AddDefs(buildDefs);
	storeEDefs.AddDefs(buildDefs);
	airpadDefs.AddDefs(buildDefs);
	assistDefs.AddDefs(buildDefs);
	factoryDefs.AddDefs(buildDefs);

	// DEBUG
//	circuit->LOG("----Metal----");
//	for (const auto& mi : metalDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | speed=%f | efficiency=%f", mi.cdef->GetDef()->GetName(),
//				mi.cdef->GetCostM(), mi.cdef->GetCostE(), mi.data.speed, mi.score);
//	}
//	circuit->LOG("----Converter----");
//	for (const auto& ci : convertDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f", ci.cdef->GetDef()->GetName(),
//				ci.cdef->GetCostM(), ci.cdef->GetCostE(), ci.data.make, ci.score);
//	}
//	circuit->LOG("----Energy----");
//	for (const auto& ei : energyDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f | limit=%i | m-income=%f | e-income=%f", ei.cdef->GetDef()->GetName(),
//				ei.cdef->GetCostM(), ei.cdef->GetCostE(), ei.data.make, ei.data.cond.score, ei.data.cond.limit, ei.data.cond.metalIncome, ei.data.cond.energyIncome);
//	}
//	circuit->LOG("----Geo----");
//	for (const auto& ci : geoDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f", ci.cdef->GetDef()->GetName(),
//				ci.cdef->GetCostM(), ci.cdef->GetCostE(), ci.data.make, ci.score);
//	}
//	std::vector<std::pair<std::string, CAvailList<SStoreExt>*>> vec = {{"Metal", &storeMDefs}, {"Energy", &storeEDefs}};
//	for (const auto& kv : vec) {
//		circuit->LOG("----%s Storage----", kv.first.c_str());
//		for (const auto& si : kv.second->GetInfos()) {
//			circuit->LOG("%s | costM=%f | costE=%f | storage=%f", si.cdef->GetDef()->GetName(),
//					si.cdef->GetCostM(), si.cdef->GetCostE(), si.data.storage);
//		}
//	}
//	circuit->LOG("----Airpad----");
//	for (const auto& pi : airpadDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", pi.cdef->GetDef()->GetName(),
//				pi.cdef->GetCostM(), pi.cdef->GetCostE(), pi.cdef->GetBuildSpeed(), pi.score);
//	}
//	circuit->LOG("----Assist----");
//	for (const auto& ni : assistDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", ni.cdef->GetDef()->GetName(),
//				ni.cdef->GetCostM(), ni.cdef->GetCostE(), ni.cdef->GetBuildSpeed(), ni.score);
//	}
//	circuit->LOG("----Factory----");
//	for (const auto& fi : factoryDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", fi.cdef->GetDef()->GetName(),
//				fi.cdef->GetCostM(), fi.cdef->GetCostE(), fi.cdef->GetBuildSpeed(), fi.score);
//	}
}

void CEconomyManager::RemoveEconomyDefs(const std::set<CCircuitDef*>& buildDefs)
{
	metalDefs.RemoveDefs(buildDefs);
	convertDefs.RemoveDefs(buildDefs);
	energyDefs.RemoveDefs(buildDefs);
	geoDefs.RemoveDefs(buildDefs);
	storeMDefs.RemoveDefs(buildDefs);
	storeEDefs.RemoveDefs(buildDefs);
	airpadDefs.RemoveDefs(buildDefs);
	assistDefs.RemoveDefs(buildDefs);
	factoryDefs.RemoveDefs(buildDefs);

	// DEBUG
//	circuit->LOG("----Remove Metal----");
//	for (const auto& mi : metalDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | speed=%f | efficiency=%f", mi.cdef->GetDef()->GetName(),
//				mi.cdef->GetCostM(), mi.cdef->GetCostE(), mi.data.speed, mi.score);
//	}
//	circuit->LOG("----Remove Converter----");
//	for (const auto& ci : convertDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f", ci.cdef->GetDef()->GetName(),
//				ci.cdef->GetCostM(), ci.cdef->GetCostE(), ci.data.make, ci.score);
//	}
//	circuit->LOG("----Remove Energy----");
//	for (const auto& ei : energyDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f | limit=%i", ei.cdef->GetDef()->GetName(),
//				ei.cdef->GetCostM(), ei.cdef->GetCostE(), ei.data.make, ei.data.cond.score, ei.data.cond.limit);
//	}
//	circuit->LOG("----Remove Geo----");
//	for (const auto& ci : geoDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | make=%f | efficiency=%f", ci.cdef->GetDef()->GetName(),
//				ci.cdef->GetCostM(), ci.cdef->GetCostE(), ci.data.make, ci.score);
//	}
//	std::vector<std::pair<std::string, CAvailList<SStoreExt>*>> vec = {{"Metal", &storeMDefs}, {"Energy", &storeEDefs}};
//	for (const auto& kv : vec) {
//		circuit->LOG("----Remove %s Storage----", kv.first.c_str());
//		for (const auto& si : kv.second->GetInfos()) {
//			circuit->LOG("%s | costM=%f | costE=%f | storage=%f", si.cdef->GetDef()->GetName(),
//					si.cdef->GetCostM(), si.cdef->GetCostE(), si.data.storage);
//		}
//	}
//	circuit->LOG("----Remove Airpad----");
//	for (const auto& pi : airpadDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", pi.cdef->GetDef()->GetName(),
//				pi.cdef->GetCostM(), pi.cdef->GetCostE(), pi.cdef->GetBuildSpeed(), pi.score);
//	}
//	circuit->LOG("----Remove Assist----");
//	for (const auto& ni : assistDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", ni.cdef->GetDef()->GetName(),
//				ni.cdef->GetCostM(), ni.cdef->GetCostE(), ni.cdef->GetBuildSpeed(), ni.score);
//	}
//	circuit->LOG("----Remove Factory----");
//	for (const auto& fi : factoryDefs.GetInfos()) {
//		circuit->LOG("%s | costM=%f | costE=%f | build_speed=%f | efficiency=%f", fi.cdef->GetDef()->GetName(),
//				fi.cdef->GetCostM(), fi.cdef->GetCostE(), fi.cdef->GetBuildSpeed(), fi.score);
//	}
}

const CEconomyManager::SSideInfo& CEconomyManager::GetSideInfo() const
{
	return sideInfos[circuit->GetSideId()];
}

float CEconomyManager::GetMetalCur()
{
	return metal.current = economy->GetCurrent(metalRes);
}

float CEconomyManager::GetMetalStore()
{
	return metal.storage = GetStorage(metalRes);
}

float CEconomyManager::GetMetalPull()
{
	if (metal.pullFrame/* + TEAM_SLOWUPDATE_RATE*/ < circuit->GetLastFrame()) {
		metal.pullFrame = circuit->GetLastFrame();
		metal.pull = economy->GetPull(metalRes) + circuit->GetTeam()->GetRulesParamFloat("extraMetalPull", 0.f);
		if (metalPullCorFrame + TEAM_SLOWUPDATE_RATE < circuit->GetLastFrame()) {
			metalPullCorFrame = -1;
			metalPullCor = 0.f;
		}
	}
	return metal.pull;
}

float CEconomyManager::GetEnergyCur()
{
	return energy.current = economy->GetCurrent(energyRes);
}

float CEconomyManager::GetEnergyStore()
{
	return energy.storage = GetStorage(energyRes);
}

float CEconomyManager::GetEnergyPull()
{
	if (energy.pullFrame/* + TEAM_SLOWUPDATE_RATE*/ < circuit->GetLastFrame()) {
		energy.pullFrame = circuit->GetLastFrame();
		float extraEnergyPull = circuit->GetTeam()->GetRulesParamFloat("extraEnergyPull", 0.f);
//		float oddEnergyOverdrive = circuit->GetTeam()->GetRulesParamFloat("OD_energyOverdrive", 0.f);
//		float oddEnergyChange = circuit->GetTeam()->GetRulesParamFloat("OD_energyChange", 0.f);
//		float extraChange = std::min(.0f, oddEnergyChange) - std::min(.0f, oddEnergyOverdrive);
//		float teamEnergyWaste = circuit->GetTeam()->GetRulesParamFloat("OD_team_energyWaste", 0.f);
//		float numAllies = circuit->GetTeam()->GetRulesParamFloat("OD_allies", 1.f);
//		if (numAllies < 1.f) {
//			numAllies = 1.f;
//		}
		energy.pull = economy->GetPull(energyRes) + extraEnergyPull/* + extraChange - teamEnergyWaste / numAllies*/;
		if (energyPullCorFrame + TEAM_SLOWUPDATE_RATE < circuit->GetLastFrame()) {
			energyPullCorFrame = -1;
			energyPullCor = 0.f;
		}
	}
	return energy.pull;
}

bool CEconomyManager::IsAllyOpenMexSpot(int spotId) const
{
	return IsOpenMexSpot(spotId) && circuit->GetMetalManager()->IsOpenSpot(spotId);
}

bool CEconomyManager::IsOpenMexSpot(int spotId) const
{
	return mexSpots[spotId].isOpen && ((isAllyMexMax ? circuit->GetMetalManager()->GetMexCount() : mexCount) < mexMax);
}

void CEconomyManager::SetOpenMexSpot(int spotId, bool value)
{
	if (mexSpots[spotId].isOpen == value) {
		return;
	}
	mexSpots[spotId].isOpen = value;
	value ? --mexCount : ++mexCount;
}

bool CEconomyManager::IsIgnorePull(const IBuilderTask* task) const
{
	if (mexMax != std::numeric_limits<decltype(mexMax)>::max()) {
		return false;
	}
	return ((task->GetBuildType() == IBuilderTask::BuildType::MEX) ||
			(task->GetBuildType() == IBuilderTask::BuildType::PYLON));
}

bool CEconomyManager::IsIgnoreStallingPull(const IBuilderTask* task) const
{
//	if (mexMax != std::numeric_limits<decltype(mexMax)>::max()) {
//		return false;  // NOTE: may completely block expansion
//	}
	if ((task->GetBuildType() == IBuilderTask::BuildType::MEX) ||
		(task->GetBuildType() == IBuilderTask::BuildType::PYLON))
	{
		return true;
	}
	return ((task->GetBuildType() == IBuilderTask::BuildType::ENERGY) &&
			circuit->GetEconomyManager()->IsEnergyStalling());
}

void CEconomyManager::CorrectResourcePull(float metal, float energy)
{
	metalPullCor += metal;
	if (metalPullCorFrame == -1) {
		metalPullCorFrame = circuit->GetLastFrame();
	}
	energyPullCor += energy;
	if (energyPullCorFrame == -1) {
		energyPullCorFrame = circuit->GetLastFrame();
	}
}

bool CEconomyManager::IsEnoughEnergy(IBuilderTask const* task, CCircuitDef const* conDef, float mod) const
{
	// FIXME: energy.pull should ignore builders on Wait, as
	//        actual energy.pull is larger than reported by engine.
	// NOTE: Doesn't count time to travel and high priority.
	//       invAvailFraction is for equal distribution.
	if (task->GetBuildType() == IBuilderTask::BuildType::ENERGY) {
		return true;
	}
	CCircuitDef const* buildDef = task->GetBuildDef();
	const float buildTime = buildDef->GetBuildTime() / conDef->GetWorkerTime();
	const float deficit = metal.current - ((GetMetalPullCor() - GetAvgMetalIncome()) * buildTime + buildDef->GetCostM());
	if (deficit >= 0.f) {
		return energy.current > (GetEnergyPullCor() - GetAvgEnergyIncome()) * buildTime + buildDef->GetCostE() * mod;
	}
	const float miRequire = buildDef->GetCostM() / buildTime;
	const float timeToDeficit = metal.current / (GetMetalPullCor() + miRequire - GetAvgMetalIncome());
	const float deficitTime = buildTime - timeToDeficit;
	const float invAvailFraction = (GetMetalPullCor() + miRequire) / GetAvgMetalIncome();
	const float eiRequire = buildDef->GetCostE() / buildTime * mod;
	return energy.current > (GetEnergyPullCor() + eiRequire - GetAvgEnergyIncome()) * timeToDeficit
			+ (GetEnergyPullCor() + eiRequire - GetAvgEnergyIncome() * invAvailFraction) * deficitTime;
}

bool CEconomyManager::IsEnoughEnergyIncome(CCircuitDef const* buildDef, CCircuitDef const* conDef) const
{
	const float buildTime = buildDef->GetBuildTime() / conDef->GetWorkerTime();
	const float eiRequire = buildDef->GetCostE() / std::max<float>(buildTime, EARLY_BUILD_SEC);
	return GetAvgEnergyIncome() > eiRequire;
}

IBuilderTask* CEconomyManager::MakeEconomyTasks(const AIFloat3& position, CCircuitUnit* unit)
{
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!builderMgr->CanEnqueueTask()) {
		return nullptr;
	}
	CMetalManager* metalMgr = circuit->GetMetalManager();
	int index = metalMgr->FindNearestCluster(position);
	if (index >= 0) {
		if (clusterInfos[index].metalFrame + FRAMES_PER_SEC >= circuit->GetLastFrame()) {
			return nullptr;
		}
		clusterInfos[index].metalFrame = circuit->GetLastFrame();
	}

	IBuilderTask* task = UpdateMetalTasks(position, unit);
	if (task != nullptr) {
		return task;
	}

	return task;
}

// batch18o [OWN FIVE] + [CONTEST ONE]
struct SBarbSpots {
	bool init = false;
	std::vector<int> own;   // at the start, or behind it (away from the map centre): the safe spots
	std::vector<int> cont;  // the rest within reach: side spots shared with a neighbour, forward/centre spots
	int nextTick = 0;
	int nextLog = 0;
	int spot = -1;          // [CONTEST ONE] the spot being contested
	int phase = 0;          // 0 ready, 1 trying, 2 holding, 3 backed off
	int t0 = 0;
	float failInc = 0.f;
	float failArmy = 0.f;
	bool failT2 = false;
	int tries = 0;
	int fails = 0;
	std::map<int, int> unheld;  // batch18o3 safe spot -> frame it was first seen unbuilt
};
static std::map<int, SBarbSpots> barbSpots;


static float BarbSpotEnv(const char* k, float d)
{
	const char* v = getenv(k);
	return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : d;
}

IBuilderTask* CEconomyManager::BarbHomeSpots(CCircuitUnit* unit)
{
	const bool ownOn = BarbOff(circuit, "BARB_OWN_FIVE") && !BarbOff(circuit, "BARB_NO_OWN_FIVE");  // batch18r opt-in (map-specific)

	const bool conOn = !BarbOff(circuit, "BARB_NO_CONTEST_ONE");
	if (unit->IsAttrBase()) {
		return nullptr;  // batch18o2
	}
	const bool barbComm = unit->GetCircuitDef()->IsRoleComm();  // batch18o3 commander fallback for spots left unbuilt
	const bool startOn = !BarbOff(circuit, "BARB_NO_START_MEX");  // batch18t [START MEX]
	const bool ownComm = ownOn && !BarbOff(circuit, "BARB_NO_OWN_COMM");
	if (barbComm && !startOn && !ownComm) {
		return nullptr;
	}


	CMetalManager* metalMgr = circuit->GetMetalManager();

	if ((!ownOn && !conOn && !startOn) || (circuit->GetFactoryManager()->GetFactoryCount() == 0) || !metalMgr->HasMetalSpots()) {  // batch18t

		return nullptr;  // the base (factory) comes first
	}
	const int frame = circuit->GetLastFrame();
	const int ai = circuit->GetSkirmishAIId();
	SBarbSpots& s = barbSpots[ai];
	const CMetalData::Metals& spots = metalMgr->GetSpots();
	const AIFloat3 start = circuit->GetSetupManager()->GetStartPos();
	if (!s.init) {
		s.init = true;
		const float nearR = BarbSpotEnv("BARB_OWN_NEAR_R", 450.f);
		const float homeR = BarbSpotEnv("BARB_OWN_R", 1150.f);
		const float backCos = BarbSpotEnv("BARB_OWN_BACK_COS", -0.3f);
		const AIFloat3 centre = CTerrainManager::GetTerrainCenter();
		const float cx = centre.x - start.x;
		const float cz = centre.z - start.z;
		const float cl = sqrtf(cx * cx + cz * cz);
		for (int i = 0; i < (int)spots.size(); ++i) {
			const AIFloat3& p = spots[i].position;
			const float dx = p.x - start.x;
			const float dz = p.z - start.z;
			const float d = sqrtf(dx * dx + dz * dz);
			if (d > homeR) {
				continue;
			}
			const float cosC = ((cl > 500.f) && (d > 1.f)) ? (dx * cx + dz * cz) / (d * cl) : 1.f;  // start at the centre: no "behind"
			if ((d <= nearR) || (cosC <= backCos)) {
				s.own.push_back(i);
			} else {
				s.cont.push_back(i);
			}
		}
		circuit->LOG("[OWN FIVE] ai=%d start=%.0f,%.0f safe=%d contested=%d (near %.0f, reach %.0f, behind cos<=%.2f)",
				ai, start.x, start.z, (int)s.own.size(), (int)s.cont.size(), nearR, homeR, backCos);
	}
	if ((frame < s.nextTick) || (unit->GetPos(frame).distance2D(start) > BarbSpotEnv("BARB_OWN_PULL_R", 2000.f))) {
		return nullptr;  // batch18o2 a worker far out is not pulled back
	}
	s.nextTick = frame + FRAMES_PER_SEC * 3;


	metalMgr->MarkAllyMexes();
	CMap* map = circuit->GetMap();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const AIFloat3& upos = unit->GetPos(frame);
	const float bdist = unit->GetCircuitDef()->GetBuildDistance();
	auto held = [metalMgr](int i) { return !metalMgr->IsOpenSpot(i); };  // own extractor (or its frame) stands there
	auto isEnemyNear = [this](const AIFloat3& p) {
		for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
			const CEnemyUnit* e = ekv.second;
			if (e->IsHidden() || !e->IsInRadarOrLOS()) {
				continue;
			}
			const CCircuitDef* ed = e->GetCircuitDef();
			if ((ed != nullptr) && !ed->IsAttacker()) {
				continue;
			}
			if (e->GetPos().SqDistance2D(p) < SQUARE(500.f)) {
				return true;
			}
		}
		return false;
	};
	auto buildDef = [this, map, terrainMgr, frame, unit, &spots](int i) -> CCircuitDef* {
		const AIFloat3& p = spots[i].position;
		for (CCircuitDef* mDef : metalDefs.GetBuildDefs(unit->GetCircuitDef())) {
			if (mDef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(mDef, p) && map->IsPossibleToBuildAt(mDef->GetDef(), p, UNIT_NO_FACING)) {
				return mDef;
			}
		}
		return nullptr;  // an enemy extractor stands there, or it is blocked
	};
	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	const bool canLog = (frame >= s.nextLog);
	if (canLog) {
		s.nextLog = frame + FRAMES_PER_SEC * 60;
	}

	// batch18o2 a queued job for a safe spot that no worker is on (commander-held or orphaned)
	auto barbFindMex = [builderMgr, &spots](int i) -> IBuilderTask* {
		const AIFloat3& p = spots[i].position;
		for (IBuilderTask* t : builderMgr->GetTasks(IBuilderTask::BuildType::MEX)) {
			if (t->GetPosition().SqDistance2D(p) < SQUARE(48.f)) {
				return t;
			}
		}
		return nullptr;
	};
	auto barbManned = [](const IBuilderTask* t) {
		for (CCircuitUnit* a : t->GetAssignees()) {
			if (!a->GetCircuitDef()->IsRoleComm()) {
				return true;
			}
		}
		return false;
	};
	IBuilderTask* pickQ = nullptr;
	float bestQ = std::numeric_limits<float>::max();
	// [OWN FIVE]
	int nHeld = 0, nQueued = 0, nBlocked = 0, nFree = 0, nDanger = 0;

	int pick = -1;
	CCircuitDef* pickDef = nullptr;
	float best = std::numeric_limits<float>::max();
	for (int i : s.own) {
		if (held(i)) {
			s.unheld.erase(i);  // batch18o3
			++nHeld;
			continue;
		}
		int& unheldSince = s.unheld[i];  // batch18o3
		if (unheldSince == 0) {
			unheldSince = frame;
		}
		const bool isStart = spots[i].position.distance2D(start) <= BarbSpotEnv("BARB_OWN_NEAR_R", 450.f);  // batch18t
		const bool act = ownOn || (startOn && isStart);
		const bool commOk = !barbComm
				|| (startOn && isStart && (spots[i].position.SqDistance2D(upos) < SQUARE(700.f)))  // batch18t commander rebuilds start extractors at once
				|| (ownComm && (frame - unheldSince >= FRAMES_PER_SEC * (int)BarbSpotEnv("BARB_OWN_COMM_SEC", 60.f)));
		if (!mexSpots[i].isOpen) {
			++nQueued;
			IBuilderTask* qt = act ? barbFindMex(i) : nullptr;  // batch18o2 (batch18t: only spots this AI acts on)
			if ((qt != nullptr) && (barbComm ? commOk : !barbManned(qt)) && qt->CanAssignTo(unit) && !isEnemyNear(spots[i].position)


				&& terrainMgr->CanReachAt(unit, spots[i].position, bdist))
			{
				const float dq = spots[i].position.SqDistance2D(upos);
				if (dq < bestQ) {
					bestQ = dq;
					pickQ = qt;
				}
			}
			continue;
		}
		CCircuitDef* mDef = buildDef(i);
		if (mDef == nullptr) {
			++nBlocked;
			continue;
		}

		++nFree;
		const AIFloat3& p = spots[i].position;
		if (isEnemyNear(p)) {
			++nDanger;
			continue;
		}
		if (!commOk || !act) {
			continue;  // batch18o3 the commander only takes spots the workers left alone for a while (batch18t: or start spots)
		}

		if (!terrainMgr->CanReachAt(unit, p, bdist)) {

			continue;
		}
		const float d = p.SqDistance2D(upos);
		if (d < best) {
			best = d;
			pick = i;
			pickDef = mDef;
		}
	}
	const bool ownDone = (nFree == 0) && (nQueued == 0);
	if (canLog) {
		circuit->LOG("[OWN FIVE] ai=%d t=%d:%02d held=%d/%d queued=%d free=%d (danger %d) enemyOrBlocked=%d | contest phase=%d spot=%d tries=%d fails=%d",
				ai, frame / 1800, (frame / 30) % 60, nHeld, (int)s.own.size(), nQueued, nFree, nDanger, nBlocked,
				s.phase, s.spot, s.tries, s.fails);  // test-only - REMOVE BEFORE UPSTREAM
	}
	if (pick >= 0) {  // batch18t: own five, or a start extractor
		const AIFloat3& p = spots[pick].position;
		circuit->LOG("[OWN FIVE] ai=%d t=%d:%02d queue %s at %.0f,%.0f (%.0f from start) for %s, held %d/%d",

				ai, frame / 1800, (frame / 30) % 60, pickDef->GetDef()->GetName(), p.x, p.z, p.distance2D(start),
				unit->GetCircuitDef()->GetDef()->GetName(), nHeld, (int)s.own.size());  // test-only - REMOVE BEFORE UPSTREAM
		return builderMgr->Enqueue(TaskB::Spot(IBuilderTask::BuildType::MEX, IBuilderTask::Priority::HIGH, pickDef, p, pick));
	}
	if (pickQ != nullptr) {  // batch18o2 (batch18t: own five, or a start extractor)

		const AIFloat3& p = pickQ->GetPosition();
		circuit->LOG("[OWN FIVE] ai=%d t=%d:%02d take over queued job at %.0f,%.0f (%.0f from start, %d on it) for %s",
				ai, frame / 1800, (frame / 30) % 60, p.x, p.z, p.distance2D(start), (int)pickQ->GetAssignees().size(),
				unit->GetCircuitDef()->GetDef()->GetName());  // test-only - REMOVE BEFORE UPSTREAM
		return pickQ;
	}

	// [CONTEST ONE]

	if (!conOn) {
		return nullptr;
	}
	const float inc = GetAvgMetalIncome();
	const float army = circuit->GetMilitaryManager()->GetArmyCost();
	const bool t2 = circuit->GetFactoryManager()->GetNoT1FacCount() > 0;
	auto fail = [&](const char* why) {
		s.phase = 3;
		s.t0 = frame;
		s.failInc = inc;
		s.failArmy = army;
		s.failT2 = t2;
		++s.fails;
		circuit->LOG("[CONTEST ONE] ai=%d t=%d:%02d FAILED spot %d (%s) - back off until stronger: income %.1f army %.0f t2=%d",
				ai, frame / 1800, (frame / 30) % 60, s.spot, why, inc, army, t2);  // test-only - REMOVE BEFORE UPSTREAM
	};
	if (s.phase == 1) {
		if (held(s.spot)) {
			s.phase = 2;
			circuit->LOG("[CONTEST ONE] ai=%d t=%d:%02d HOLDING spot %d after %d s", ai, frame / 1800, (frame / 30) % 60,
					s.spot, (frame - s.t0) / FRAMES_PER_SEC);  // test-only - REMOVE BEFORE UPSTREAM
		} else if (mexSpots[s.spot].isOpen && (frame - s.t0 > FRAMES_PER_SEC * 10)) {
			fail("job dropped");
		} else if (frame - s.t0 > FRAMES_PER_SEC * (int)BarbSpotEnv("BARB_CONTEST_TIMEOUT", 240.f)) {
			fail("too slow");
		}
	} else if (s.phase == 2) {
		if (!held(s.spot)) {
			fail("extractor lost");
		}
	} else if (s.phase == 3) {
		const float k = BarbSpotEnv("BARB_CONTEST_STRONGER", 1.3f);
		const bool stronger = (inc >= std::max(s.failInc * k, s.failInc + 3.f)) && (army >= std::max(s.failArmy * k, s.failArmy + 500.f));
		if ((frame - s.t0 >= FRAMES_PER_SEC * (int)BarbSpotEnv("BARB_CONTEST_WAIT", 120.f)) && (stronger || (t2 && !s.failT2))) {
			s.phase = 0;
			circuit->LOG("[CONTEST ONE] ai=%d t=%d:%02d ready again: income %.1f (was %.1f) army %.0f (was %.0f) t2=%d",
					ai, frame / 1800, (frame / 30) % 60, inc, s.failInc, army, s.failArmy, t2);  // test-only - REMOVE BEFORE UPSTREAM
		}
	} else if (ownDone && !unit->GetCircuitDef()->IsRoleComm()) {
		int cpick = -1;
		CCircuitDef* cDef = nullptr;
		float cBest = std::numeric_limits<float>::max();
		for (int i : s.cont) {
			if (held(i) || !mexSpots[i].isOpen) {
				continue;
			}
			const AIFloat3& p = spots[i].position;
			CCircuitDef* mDef = buildDef(i);
			if ((mDef == nullptr) || isEnemyNear(p) || !terrainMgr->CanReachAtSafe(unit, p, bdist)) {
				continue;
			}
			const float score = circuit->GetThreatMap()->GetThreatAt(p) * 10000.f + p.distance2D(start);
			if (score < cBest) {
				cBest = score;
				cpick = i;
				cDef = mDef;
			}
		}
		if (cpick >= 0) {
			s.phase = 1;
			s.spot = cpick;
			s.t0 = frame;
			++s.tries;
			const AIFloat3& p = spots[cpick].position;
			circuit->LOG("[CONTEST ONE] ai=%d t=%d:%02d TRY spot %d %s at %.0f,%.0f (%.0f from start) threat %.0f by %s, income %.1f army %.0f",
					ai, frame / 1800, (frame / 30) % 60, cpick, cDef->GetDef()->GetName(), p.x, p.z, p.distance2D(start),
					circuit->GetThreatMap()->GetThreatAt(p), unit->GetCircuitDef()->GetDef()->GetName(), inc, army);  // test-only - REMOVE BEFORE UPSTREAM
			return builderMgr->Enqueue(TaskB::Spot(IBuilderTask::BuildType::MEX, IBuilderTask::Priority::HIGH, cDef, p, cpick));
		}
	}
	return nullptr;
}

IBuilderTask* CEconomyManager::BarbConvEarly(CCircuitUnit* unit)
  // batch18g4 [CONV EARLY]
{
	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	{  // [CONV EARLY] batch18g: steady energy surplus -> converters early, in small groups at the back of the base
		const int frame = circuit->GetLastFrame();  // batch18g3: runs before the stalling branch now
		CTerrainManager* terrainMgr = circuit->GetTerrainManager();
		static std::map<int, int> barbSurplusSince;
		static std::map<int, int> barbConvELog;
		const int barbAi = circuit->GetSkirmishAIId();
		int& sinceS = barbSurplusSince.emplace(barbAi, -1).first->second;
		CCircuitDef* convDefE = nullptr;
		const SConvertExt* cextE = nullptr;
		if (!BarbOff(circuit, "BARB_NO_CONV_EARLY") && convertDefs.HasAvail()) {
			const AIFloat3& mb = circuit->GetSetupManager()->GetMetalBase();
			// batch18g6: steady mode ignores the config's converter lock ("since": 300 on hard), START decides instead
			const char* barbMv = getenv("BARB_CONV_EARLY_MODE");
			const bool barbIgnoreSince = !((barbMv != nullptr) && (strcmp(barbMv, "surplus") == 0))
					&& (getenv("BARB_CONV_EARLY_KEEP_SINCE") == nullptr);
			convDefE = convertDefs.GetBestDef([frame, terrainMgr, &mb, barbIgnoreSince](CCircuitDef* cdef, const SConvertExt& data) {
				return !data.isOld && (barbIgnoreSince ? cdef->IsAvailable() : cdef->IsAvailable(frame))
						&& terrainMgr->CanBeBuiltAt(cdef, mb);
			});

			cextE = (convDefE != nullptr) ? convertDefs.GetAvailInfo(convDefE) : nullptr;
		}
		const float surplusE = GetAvgEnergyIncome() - GetEnergyPull();
		const char* barbModeV = getenv("BARB_CONV_EARLY_MODE");  // batch18g2: "surplus" = the 18g trigger - test-only
		const bool barbSurplusMode = (barbModeV != nullptr) && (strcmp(barbModeV, "surplus") == 0);
		const bool barbShortE = barbSurplusMode ? IsEnergyStalling()  // batch18g3: short = bank < BANK (batch18g4 setting)
				: (GetEnergyCur() < GetEnergyStore() * BarbEnvF("BARB_CONV_EARLY_BANK", 0.2f));

		if ((cextE == nullptr) || (cextE->energyUse <= 0.f) || barbShortE
			|| (barbSurplusMode && (surplusE < 0.5f * cextE->energyUse))
			|| (!barbSurplusMode && (frame < FRAMES_PER_SEC * BarbEnvF("BARB_CONV_EARLY_START", 120.f))))  // batch18g4
  // batch18g2 "steady": from 2:00, while energy is not short
		{

			sinceS = -1;
		} else if (sinceS < 0) {
			sinceS = frame;
		}
		const unsigned int queuedE = builderMgr->GetTasks(IBuilderTask::BuildType::CONVERT).size();
		static std::map<int, int> barbLastQ;  // batch18g4: pace between new jobs
		int& lastQ = barbLastQ.emplace(barbAi, -FRAMES_PER_SEC * 600).first->second;
		const float holdS = barbSurplusMode ? 15.f : BarbEnvF("BARB_CONV_EARLY_HOLD", 10.f);
		const float paceS = barbSurplusMode ? 5.f : BarbEnvF("BARB_CONV_EARLY_PACE", 20.f);
		{  // [CONVG] batch18g5 test-only: why the check did (not) queue a job - REMOVE BEFORE UPSTREAM
			struct SBarbGate { int calls = 0, nodef = 0, shortE = 0, early = 0, hold = 0, pace = 0, mfull = 0, queue = 0, budget = 0, ok = 0, last = 0; };
			static std::map<int, SBarbGate> barbGate;
			SBarbGate& bg = barbGate[barbAi];
			++bg.calls;
			if (cextE == nullptr) {
				++bg.nodef;
			} else if (barbShortE) {
				++bg.shortE;
			} else if (!barbSurplusMode && (frame < FRAMES_PER_SEC * BarbEnvF("BARB_CONV_EARLY_START", 120.f))) {
				++bg.early;
			} else if ((sinceS < 0) || (frame - sinceS < FRAMES_PER_SEC * holdS)) {
				++bg.hold;
			} else if (frame - lastQ < FRAMES_PER_SEC * paceS) {
				++bg.pace;
			} else if (IsMetalFull()) {
				++bg.mfull;
			} else if (queuedE >= (unsigned)BarbEnvF("BARB_CONV_EARLY_QUEUE", 3.f)) {
				++bg.queue;
			} else {
				int ownedG = 0;
				for (const auto& kv : circuit->GetTeamUnits()) {
					if (convertDefs.GetAvailInfo(kv.second->GetCircuitDef()) != nullptr) {
						++ownedG;
					}
				}
				const int budgetG = std::max(barbSurplusMode ? 0 : (int)BarbEnvF("BARB_CONV_EARLY_MIN", 2.f),
						(int)(GetAvgEnergyIncome() / (BarbEnvF("BARB_CONV_EARLY_PER", 1.5f) * cextE->energyUse)  /* batch18g6 setting */));
				if (ownedG + (int)queuedE >= budgetG) {
					++bg.budget;
				} else {
					++bg.ok;
				}
			}
			if (frame - bg.last >= FRAMES_PER_SEC * 30) {
				const float sto = std::max(1.f, GetEnergyStore());
				circuit->LOG("[CONVG] ai=%d f=%d calls=%d nodef=%d short=%d early=%d hold=%d pace=%d mfull=%d queue=%d budget=%d ok=%d bank=%.0f inc=%.0f pull=%.0f",
						barbAi, frame, bg.calls, bg.nodef, bg.shortE, bg.early, bg.hold, bg.pace, bg.mfull, bg.queue, bg.budget, bg.ok,
						100.f * GetEnergyCur() / sto, GetAvgEnergyIncome(), GetEnergyPull());
				bg = SBarbGate();
				bg.last = frame;
			}
		}
		if ((sinceS >= 0) && (frame - sinceS >= FRAMES_PER_SEC * holdS) && (frame - lastQ >= FRAMES_PER_SEC * paceS)

			&& !IsMetalFull() && (queuedE < (unsigned)BarbEnvF("BARB_CONV_EARLY_QUEUE", 3.f)))
		{

			int owned = 0;
			for (const auto& kv : circuit->GetTeamUnits()) {
				if (convertDefs.GetAvailInfo(kv.second->GetCircuitDef()) != nullptr) {
					++owned;
				}
			}
			const int budget = std::max(barbSurplusMode ? 0 : (int)BarbEnvF("BARB_CONV_EARLY_MIN", 2.f),  // batch18g4 setting
  // batch18g2: 2 to start with in "steady" mode
					(int)(GetAvgEnergyIncome() / (BarbEnvF("BARB_CONV_EARLY_PER", 1.5f) * cextE->energyUse)  /* batch18g6 setting */));  // at most ~2/3 of income feeds converters

			const int n = owned + (int)queuedE;
			if (n < budget) {
				const int g = n / 4;  // groups of 4, so one blast does not chain through all of them
				AIFloat3 gpos = circuit->GetSetupManager()->GetMetalBase();
				if (g > 0) {
					const float a = 2.4f * g;
					const float r = 220.f * std::sqrt((float)g);
					gpos.x += r * std::cos(a);
					gpos.z += r * std::sin(a);
					CTerrainManager::CorrectPosition(gpos);
				}
				if (!terrainMgr->CanBeBuiltAt(convDefE, gpos)) {
					gpos = circuit->GetSetupManager()->GetMetalBase();
				}
				lastQ = frame;  // batch18g4: the next one after PACE seconds

				if (barbConvELog[barbAi]++ < 40) {  // test-only
					circuit->LOG("[CONVE] ai=%d f=%d queued %s surplus=%.0f use=%.0f owned=%d queued=%d budget=%d group=%d mode=%s",
							barbAi, frame, convDefE->GetDef()->GetName(), surplusE, cextE->energyUse, owned, (int)queuedE, budget, g,
							barbSurplusMode ? "surplus" : "steady");

				}
				return builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::CONVERT,
						IBuilderTask::Priority::NORMAL, convDefE, gpos, 0.f, true));
			}
		}
	}


	return nullptr;
}

IBuilderTask* CEconomyManager::UpdateMetalTasks(const AIFloat3& position, CCircuitUnit* unit)
{
	assert(unit != nullptr);
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	SBarbBoMex& barbBs = barbBoMex[circuit->GetSkirmishAIId()];  // batch18b
	++barbBs.calls;
	if (!builderMgr->CanEnqueueTask(16)) {
		++barbBs.cantQ;  // batch18b
		return nullptr;
	}

	{  // [CONV EARLY] batch18g4: now a method
		IBuilderTask* barbCe = BarbConvEarly(unit);
		if (barbCe != nullptr) {
			return barbCe;
		}
	}

	if (IsEnergyStalling()) {
		++barbBs.stallE;  // batch18b
		BarbESrc(circuit->GetSkirmishAIId(), 1);  // batch18i
		return UpdateEnergyTasks(position, unit);

	}


	// batch18o2: [OWN FIVE] + [CONTEST ONE] moved to CBuilderManager::MakeBuilderTask (the worker that asked takes the job)

	IBuilderTask* task = nullptr;
	const int frame = circuit->GetLastFrame();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	if ((builderMgr->GetTasks(IBuilderTask::BuildType::MEXUP).size() < numMexUp) && (GetAvgMetalIncome() > 10.f)) {

		const std::vector<CCircuitDef*>& mexDefOptions = metalDefs.GetBuildDefs(unit->GetCircuitDef());
		std::vector<std::pair<CCircuitDef*, float>> mexDefs;
		float maxRange = 0.f;
		for (auto it = mexDefOptions.begin(); it != mexDefOptions.end(); ++it) {
			CCircuitDef* mDef = *it;
			if (mDef->IsAvailable(frame)) {
				mexDefs.push_back(std::make_pair(mDef, mDef->GetExtractsM()));
				const float range = mDef->GetExtrRangeM();
				if (maxRange < range) {
					maxRange = range;
				}
			}
		}
		if (!mexDefs.empty()) {
			CMetalManager* metalMgr = circuit->GetMetalManager();
			const CMetalData::Metals& spots = metalMgr->GetSpots();
			CCircuitDef* mexDef = nullptr;
			CMetalData::PointPredicate predicate = [this, &spots, &mexDefs, maxRange, terrainMgr, unit, &mexDef](int index) {
				const AIFloat3& pos = spots[index].position;
				if (true/*!IsOpenMexSpot(index)*/
					&& !IsUpgradingMexSpot(index)
					&& terrainMgr->CanReachAtSafe(unit, pos, unit->GetCircuitDef()->GetBuildDistance()))  // hostile environment
				{
					const auto& unitIds = circuit->GetCallback()->GetFriendlyUnitIdsIn(pos, maxRange, false);
					float curExtract = -1.f;
					for (ICoreUnit::Id unitId : unitIds) {
						CAllyUnit* curMex = circuit->GetFriendlyUnit(unitId);  // CCircuitUnit* curMex = circuit->GetTeamUnit(unitId);
						if (curMex == nullptr) {
							continue;
						}
						const float extract = curMex->GetCircuitDef()->GetExtractsM();
						if (curExtract < extract) {
							curExtract = extract;
						}
					}
					if (curExtract <= 0.f) {
						return false;
					}
					for (const auto& pair : mexDefs) {
						if ((curExtract < pair.second) && terrainMgr->CanBeBuiltAt(pair.first, pos)) {
							mexDef = pair.first;
							return true;
						}
					}
				}
				return false;
			};
//			const AIFloat3& searchPos = circuit->GetSetupManager()->GetBasePos();
			int index = metalMgr->GetSpotToUpgrade(/*searchPos*/position, predicate);
			builderMgr->SetCanUpMex(unit->GetCircuitDef(), index != -1);
			if (index != -1) {
				const AIFloat3& pos = spots[index].position;
				task = builderMgr->Enqueue(TaskB::Spot(IBuilderTask::BuildType::MEXUP,
						IBuilderTask::Priority::HIGH, mexDef, pos, index));
				++barbBs.up;  // batch18b
				return task;
			}
		}
	}

	{  // [CONVERT SURPLUS] batch18f: energy thrown away at full storage -> convert it, even while extractor spots are open

		static std::map<int, int> barbFullSince;
		static std::map<int, int> barbConvLog;
		int& since = barbFullSince.emplace(circuit->GetSkirmishAIId(), -1).first->second;
		if (!IsEnergyFull()) {
			since = -1;
		} else if (since < 0) {
			since = frame;
		}
		if ((since >= 0) && (frame - since >= FRAMES_PER_SEC * 10) && !BarbOff(circuit, "BARB_NO_CONVERT_SURPLUS")
			&& convertDefs.HasAvail() && !IsMetalFull()
			&& (builderMgr->GetTasks(IBuilderTask::BuildType::CONVERT).size() < 2))
		{
			const AIFloat3& cpos = circuit->GetSetupManager()->GetMetalBase();
			CCircuitDef* convertDef = convertDefs.GetBestDef([frame, terrainMgr, &cpos](CCircuitDef* cdef, const SConvertExt& data) {
				return !data.isOld && cdef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(cdef, cpos);
			});
			const SConvertExt* cext = (convertDef != nullptr) ? convertDefs.GetAvailInfo(convertDef) : nullptr;
			const float surplus = GetAvgEnergyIncome() - GetEnergyPull();
			if ((cext != nullptr) && (surplus > 0.5f * cext->energyUse)) {
				since = frame;  // the next one only after another 10 s of full storage
				if (barbConvLog[circuit->GetSkirmishAIId()]++ < 30) {  // test-only
					circuit->LOG("[CONV] ai=%d f=%d queued %s surplus=%.0f use=%.0f make=%.2f", circuit->GetSkirmishAIId(), frame,
							convertDef->GetDef()->GetName(), surplus, cext->energyUse, cext->make);
				}
				return builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::CONVERT,
						IBuilderTask::Priority::NORMAL, convertDef, cpos, 0.f, true));
			}
		}
	}

	CMetalManager* metalMgr = circuit->GetMetalManager();
	CCircuitDef* mexDef = nullptr;
	const unsigned int mexTaskSize = builderMgr->GetTasks(IBuilderTask::BuildType::MEX).size();

	if (mexTaskSize >= (unsigned)mexMax) {  // batch18b
		++barbBs.maxHit;
	} else if (builderMgr->CanUpMex(unit->GetCircuitDef())) {
		++barbBs.canUp;
	}
	if (mexTaskSize < (unsigned)mexMax/*builderMgr->GetWorkerCount() * 2 + 1*/
		&& ((GetAvgMetalIncome() < 100.f) || !IsMetalFull())
		&& !builderMgr->CanUpMex(unit->GetCircuitDef()))
	{
		const std::vector<CCircuitDef*>& mexDefOptions = metalDefs.GetBuildDefs(unit->GetCircuitDef());
		std::vector<CCircuitDef*> mexDefs;
		for (CCircuitDef* mDef : mexDefOptions) {
			if (mDef->IsAvailable(frame)) {
				mexDefs.push_back(mDef);
			}
		}
		if (!mexDefs.empty()) {
			const CMetalData::Metals& spots = metalMgr->GetSpots();
			CMap* map = circuit->GetMap();
			// [ECO RECOVER]
			const float recoverRadius = CCombatTask::GetEcoRecoverRadius(circuit);
			const bool recovering = (recoverRadius > 0.f);
			const AIFloat3 homePos = circuit->GetSetupManager()->GetBasePos();
			auto isEnemyNear = [this](const AIFloat3& p) {
				for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
					const CEnemyUnit* e = ekv.second;
					if (e->IsHidden() || !e->IsInRadarOrLOS()) {
						continue;
					}
					const CCircuitDef* ed = e->GetCircuitDef();
					if ((ed != nullptr) && !ed->IsAttacker()) {
						continue;
					}
					if (e->GetPos().SqDistance2D(p) < SQUARE(500.f)) {
						return true;
					}
				}
				return false;
			};
			const char* barbBoMexRv = getenv("BARB_BO_MEX_R");  // batch18f test-only "boxed in" drill - REMOVE BEFORE UPSTREAM
			const float barbBoMexR = (barbBoMexRv != nullptr) ? (float)atof(barbBoMexRv) : 0.f;
			// NOTE: threatmap type is set outside
			CMetalData::PointPredicate predicate = [this, &spots, map, &mexDefs, terrainMgr, unit, &mexDef,
					recovering, recoverRadius, &homePos, &isEnemyNear, barbBoMexR](int index) {

				const AIFloat3& pos = spots[index].position;
				SBarbBoMex& bsp = barbBoMex[circuit->GetSkirmishAIId()];  // batch18b
				if (!IsAllyOpenMexSpot(index)) {
					++bsp.pOpen;
				} else if (terrainMgr->IsZoneAlly(pos)) {
					++bsp.pZone;
				}
				if (IsAllyOpenMexSpot(index) && !terrainMgr->IsZoneAlly(pos)
					&& ((barbBoMexR <= 0.f) || (pos.SqDistance2D(homePos) < SQUARE(barbBoMexR)))  // batch18f test-only
					&& (recovering
  // [ECO RECOVER] near base and clear of armed enemies, nearest to base first
						? ((pos.SqDistance2D(homePos) < SQUARE(recoverRadius)) && !isEnemyNear(pos)
							&& terrainMgr->CanReachAt(unit, pos, unit->GetCircuitDef()->GetBuildDistance()))
						: terrainMgr->CanReachAtSafe(unit, pos, unit->GetCircuitDef()->GetBuildDistance())))  // hostile environment
				{
					for (CCircuitDef* mDef : mexDefs) {
						if (terrainMgr->CanBeBuiltAt(mDef, pos)
							&& map->IsPossibleToBuildAt(mDef->GetDef(), pos, UNIT_NO_FACING))
						{
							mexDef = mDef;
							++bsp.pOk;  // batch18b
							return true;
						}
					}
				}
				if (IsAllyOpenMexSpot(index) && !terrainMgr->IsZoneAlly(pos)) {
					++bsp.pRB;  // batch18b: open, not an ally zone, but unreachable/unsafe or unbuildable
					const float bd = unit->GetCircuitDef()->GetBuildDistance();  // batch18q which one
					const bool home = pos.SqDistance2D(homePos) < SQUARE(1500.f);
					if (!terrainMgr->CanReachAt(unit, pos, bd)) {
						++bsp.pUnreach;
						bsp.hUnreach += home ? 1 : 0;
					} else if (!terrainMgr->CanReachAtSafe(unit, pos, bd)) {
						++bsp.pUnsafe;
						bsp.hUnsafe += home ? 1 : 0;
					} else {
						++bsp.pBlocked;
						bsp.hBlocked += home ? 1 : 0;
					}
				}

				return false;
			};
			int index = metalMgr->GetSpotToBuild(recovering ? homePos : position, predicate);  // [ECO RECOVER]
			if (index != -1) {  // batch18b
				++barbBs.made;
			} else {
				++barbBs.none;
			}
			if (index != -1) {
				const AIFloat3& pos = spots[index].position;
				task = builderMgr->Enqueue(TaskB::Spot(IBuilderTask::BuildType::MEX,
						IBuilderTask::Priority::HIGH, mexDef, pos, index));
				return task;
			}
		}
	}

	if (convertDefs.HasAvail() && IsEnergyFull() && !IsMetalFull()
		&& (builderMgr->GetTasks(IBuilderTask::BuildType::CONVERT).size() < 2)
		&& ((mexTaskSize == 0) || (builderMgr->GetWorkerCount() > circuit->GetMilitaryManager()->GetGuardTaskNum() + 1)))
	{
		const AIFloat3& pos = circuit->GetSetupManager()->GetMetalBase();
		CCircuitDef* convertDef = convertDefs.GetBestDef([frame, terrainMgr, &pos](CCircuitDef* cdef, const SConvertExt& data) {
			return !data.isOld && cdef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(cdef, pos);
		});
		if (convertDef != nullptr) {
			// NOTE: Next check may prevent converters even when open mex-spot is far
			//       away in unknown territory.
//			const SConvertExt* convertExt = convertDefs.GetAvailInfo(convertDef);
//			if ((mexDef == nullptr) || (convertExt->make / convertDef->GetCostM() >= metalMgr->GetSpotAvgIncome() * mexDef->GetExtractsM() / mexDef->GetCostM())) {
				task = builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::CONVERT,
										   IBuilderTask::Priority::NORMAL, convertDef, pos, 0.f, true));
				return task;
//			}
		}
	}

	return UpdateReclaimTasks(position, unit);
}

IBuilderTask* CEconomyManager::UpdateReclaimTasks(const AIFloat3& position, CCircuitUnit* unit, bool isNear)
{
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (/*!builderManager->CanEnqueueTask() || */(unit == nullptr) || !unit->GetCircuitDef()->IsAbleToReclaim()) {
		return nullptr;
	}

	bool isResurrect = unit->GetCircuitDef()->IsAbleToResurrect();  // false;
	if (IsMetalFull() || (builderMgr->GetTasks(IBuilderTask::BuildType::RECLAIM).size() >= builderMgr->GetWorkerCount() / 2)) {
//		isResurrect = unit->GetCircuitDef()->IsAbleToResurrect();
		if (!isResurrect) {
			return nullptr;
		}
	}

	std::vector<Feature*> features;
	if (isNear) {
		const float distance = unit->GetCircuitDef()->GetSpeed() * ((GetMetalPull() * 0.8f > GetAvgMetalIncome()) ? 60 : 20);
		features = std::move(circuit->GetCallback()->GetFeaturesIn(position, distance));
	} else {
		features = std::move(circuit->GetCallback()->GetFeatures());
	}
	if (features.empty()) {
		return nullptr;
	}

	COOAICallback* clb = circuit->GetCallback();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	AIFloat3 pos;
	float cost = .0f;
	float minSqDist = std::numeric_limits<float>::max();
	for (Feature* feature : features) {
		AIFloat3 featPos = feature->GetPosition();
		CTerrainManager::CorrectPosition(featPos);  // Impulsed flying feature
		if (!terrainMgr->CanReachAtSafe2(unit, featPos, unit->GetCircuitDef()->GetBuildDistance())) {
			continue;
		}
		FeatureDef* featDef;
		if (isResurrect) {
			if (!clb->Feature_IsResurrectable(feature->GetFeatureId())) {
				continue;
			}
			featDef = feature->GetDef();
		} else {
			featDef = feature->GetDef();
			if (!featDef->IsReclaimable()) {
				delete featDef;
				continue;
			}
		}
		float reclaimValue = featDef->GetContainedResource(metalRes)/* * feature->GetReclaimLeft()*/;
		delete featDef;
		if (reclaimValue < 1.0f) {
			continue;
		}
		float sqDist = position.SqDistance2D(featPos);
		if (sqDist < minSqDist) {
			pos = featPos;
			cost = reclaimValue;
			minSqDist = sqDist;
		}
	}
	utils::free_clear(features);

	IBuilderTask* task = nullptr;
	if (minSqDist < std::numeric_limits<float>::max()) {
		task = builderMgr->GetReclaimFeatureTask(pos, 8.0f/*unit->GetCircuitDef()->GetBuildDistance()*/);
		const bool isPureRez = isResurrect && !unit->GetCircuitDef()->IsBuilder()
				&& (!BarbOff(circuit, "BARB_NO_REZ_FIRST"));  // [REZ FIRST] don't fold rez bots into a reclaim job
		if ((task != nullptr) && !isPureRez) {
			return task;
		}
		task = builderMgr->GetResurrectTask(pos, 8.0f/*unit->GetCircuitDef()->GetBuildDistance()*/);
		if (isResurrect) {
			if (task == nullptr) {
				task = builderMgr->Enqueue(TaskB::Resurrect(IBuilderTask::Priority::HIGH, pos, cost, FRAMES_PER_SEC * 300,
										   8.0f/*unit->GetCircuitDef()->GetBuildDistance()*/));
			}
		} else if (task == nullptr) {
			task = builderMgr->Enqueue(TaskB::Reclaim(IBuilderTask::Priority::HIGH, pos, cost, FRAMES_PER_SEC * 300,
									   8.0f/*unit->GetCircuitDef()->GetBuildDistance()*/));
		} else {
			task = nullptr;
		}
	}

	return task;
}

// [EGATE] batch18i test-only: why energy jobs are queued - REMOVE BEFORE UPSTREAM
namespace {
struct SBarbEGate {
	int last = 0, cantQ = 0, req = 0, made = 0, geo = 0, noPos = 0;
	int src[7] = {0, 0, 0, 0, 0, 0, 0};
	std::map<std::string, int> defs;
};
std::map<int, SBarbEGate> barbEGate;
std::map<int, int> barbESrcNext;
}  // namespace

void CEconomyManager::BarbESrc(int ai, int src)  // batch18i
{
	barbESrcNext[ai] = src;
}

IBuilderTask* CEconomyManager::UpdateEnergyTasks(const AIFloat3& position, CCircuitUnit* unit)
{
	ZoneScoped;

	const int barbEAi = circuit->GetSkirmishAIId();  // [EGATE] batch18i
	SBarbEGate& eg = barbEGate[barbEAi];
	{
		int barbSrc = barbESrcNext[barbEAi];
		barbESrcNext[barbEAi] = 0;
		++eg.src[(barbSrc >= 0 && barbSrc < 7) ? barbSrc : 0];
		const int f = circuit->GetLastFrame();
		if (f - eg.last >= FRAMES_PER_SEC * 30) {
			std::string d;
			for (const auto& kv : eg.defs) {
				d += kv.first + ":" + std::to_string(kv.second) + " ";
			}
			circuit->LOG("[EGATE] ai=%d t=%d:%02d calls stall=%d fac=%d nano=%d idle=%d efin=%d ereev=%d other=%d | cantQ=%d req=%d made=%d geo=%d noPos=%d | eInc=%.0f ePull=%.0f eCur=%.0f eSto=%.0f stallE=%d mInc=%.1f mPull=%.1f mCur=%.0f | made: %s",
					barbEAi, f / (FRAMES_PER_SEC * 60), (f / FRAMES_PER_SEC) % 60,
					eg.src[1], eg.src[2], eg.src[3], eg.src[4], eg.src[5], eg.src[6], eg.src[0],
					eg.cantQ, eg.req, eg.made, eg.geo, eg.noPos,
					GetAvgEnergyIncome(), GetEnergyPull(), GetEnergyCur(), GetEnergyStore(), IsEnergyStalling() ? 1 : 0,
					GetAvgMetalIncome(), GetMetalPull(), GetMetalCur(), d.empty() ? "-" : d.c_str());
			eg = SBarbEGate();
			eg.last = f;
		}
	}
	bool barbEMade = false;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!builderMgr->CanEnqueueTask(32)) {
		++eg.cantQ;  // batch18i
		return nullptr;
	}


	// check energy / metal ratio
	float metalIncome = GetAvgMetalIncome();
	float energyIncome = GetAvgEnergyIncome();
	bool isEnergyStalling = IsEnergyStalling();
	// TODO: e-stalling needs separate array of energy-defs sorted by cost

	// Select proper energy UnitDef to build
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CCircuitDef* bestDef = nullptr;
	CCircuitDef* hopeDef = nullptr;
	metalIncome = std::min(metalIncome, energyIncome) * energyFactor;
	const float buildPower = std::min(builderMgr->GetBuildPower(), metalIncome);
	energyIncome *= isEnergyStalling ? 0.5f : 1.f;
	if (isEnergyRequired) {
		++eg.req;  // batch18i
	}
	isEnergyStalling |= isEnergyRequired;

	bool isLastHope = isEnergyStalling;
	const int frame = circuit->GetLastFrame();
	float bestResDist = std::numeric_limits<float>::max();

	std::map<CCircuitDef::Id, int> defCounts;
	for (IBuilderTask* task : builderMgr->GetTasks(IBuilderTask::BuildType::ENERGY)) {
		++defCounts[task->GetBuildDef()->GetId()];
	}

	const auto& infos = energyDefs.GetInfos();
	const float curWind = circuit->GetMap()->GetCurWind();
	auto checkWind = [curWind, terrainMgr, position, metalIncome, energyIncome, &infos](unsigned i) {
		int lowerIdx = -1;
		for (unsigned j = i + 1; j < infos.size(); ++j) {
			if ((infos[j].data.cond.metalIncome < metalIncome)
				&& (infos[j].data.cond.energyIncome < energyIncome)
				&& terrainMgr->CanBeBuiltAtSafe(infos[j].cdef, position))
			{
				lowerIdx = j;
				break;
			}
		}
		return (lowerIdx < 0) || (SQUARE(curWind) / SQUARE(infos[i].data.make) * infos[i].score > infos[lowerIdx].score);
	};

	for (unsigned i = 0; i < infos.size(); ++i) {  // sorted by high-tech first
		const auto& engy = infos[i];
		if (engy.data.isOld || !engy.cdef->IsAvailable(frame)
			|| !terrainMgr->CanBeBuiltAtSafe(engy.cdef, position))
		{
			continue;
		}

		if (engy.cdef->GetCount() < engy.data.cond.limit) {
			isLastHope = false;
			if (defCounts[engy.cdef->GetId()] < (int)(buildPower / engy.cdef->GetCostM() * 4 + 1)) {
				if (engy.cdef->IsWind() && !checkWind(i)) {
					continue;
				}
				if ((engy.data.cond.metalIncome < metalIncome) && (engy.data.cond.energyIncome < energyIncome)) {
					bestDef = engy.cdef;
					break;
				} else {
					const float resDist = ((engy.data.cond.metalIncome < metalIncome) ? 0.f : (engy.data.cond.metalIncome - metalIncome))
							+ ((engy.data.cond.energyIncome < energyIncome) ? 0.f : GetEcoEM() * (engy.data.cond.energyIncome - energyIncome));
					if (bestResDist > resDist) {
						bestResDist = resDist;
						bestDef = engy.cdef;
					}
				}
			} else if ((engy.data.cond.metalIncome < metalIncome)
				&& (engy.data.cond.energyIncome < energyIncome))
			{
				bestDef = nullptr;
				break;
			}
		} else if (!isEnergyStalling) {
			bestDef = nullptr;
			break;
		} else if (hopeDef == nullptr) {
			hopeDef = engy.cdef;
			isLastHope = isLastHope && (defCounts[engy.cdef->GetId()] < (int)(buildPower / engy.cdef->GetCostM() * 4 + 1));
		}
	}

	if (isLastHope) {
		bestDef = hopeDef;
	}
	if (bestDef == nullptr) {
		++eg.geo;  // batch18i
		return UpdateGeoTasks(position, unit);
	}


	// Find place to build
	// TODO: Add place finder
	// 1) at very this position
	// 2) near mex
	// 3) at resource base (separate metal / energy)
	// 4) at production base
	CSetupManager* setupMgr = circuit->GetSetupManager();
	AIFloat3 buildPos = -RgtVector;
	if (bestDef->IsAttrBase()) {
		buildPos = (bestDef->GetCostM() < 1000.0f) ? setupMgr->GetEnergyBase() : setupMgr->GetEnergyBase2();
		CCircuitDef* bdef = (unit == nullptr) ? bestDef : unit->GetCircuitDef();
		buildPos = circuit->GetTerrainManager()->GetBuildPosition(bdef, buildPos);
	} else {
		if (terrainMgr->IsZoneAlly(position)
			|| ((circuit->GetFactoryManager()->GetFactoryCount() > 0) && (position.SqDistance2D(setupMgr->GetSmallEnergyPos()) < SQUARE(600.f))
				&& ((unit == nullptr) || !unit->GetCircuitDef()->IsRoleComm())))  // TODO: instead of isComm check isFast
		{
			buildPos = setupMgr->GetSmallEnergyPos();
		} else {
			buildPos = position + (position - terrainMgr->GetTerrainCenter()).Normalize2D() * (bestDef->GetRadius() + SQUARE_SIZE * 6);  // geom::get_radial_pos(position, bestDef->GetRadius() + SQUARE_SIZE * 6);
		}
		CTerrainManager::CorrectPosition(buildPos);
	}

	if (geom::is_valid(buildPos) && terrainMgr->CanBeBuiltAtSafe(bestDef, buildPos) &&
		((unit == nullptr) || terrainMgr->CanReachAtSafe(unit, buildPos, unit->GetCircuitDef()->GetBuildDistance())))
	{
		IBuilderTask::Priority priority = isEnergyStalling
				? (IsEnergyEmpty() ? IBuilderTask::Priority::NOW : IBuilderTask::Priority::HIGH)
				: IBuilderTask::Priority::NORMAL;
		IBuilderTask* task = builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::ENERGY,
												 priority, bestDef, buildPos, 0.f, true));
		++eg.made;  // batch18i
		++eg.defs[bestDef->GetDef()->GetName()];
		barbEMade = true;

		if ((unit == nullptr) || unit->GetCircuitDef()->CanBuild(bestDef)) {
			return task;
		}
	}

	if (!barbEMade) {
		++eg.noPos;  // batch18i
	}
	return nullptr;
}

IBuilderTask* CEconomyManager::UpdateGeoTasks(
const AIFloat3& position, CCircuitUnit* unit)
{
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!builderMgr->CanEnqueueTask(32) || !builderMgr->GetTasks(IBuilderTask::BuildType::GEO).empty() || !geoDefs.HasAvail()) {
		return nullptr;
	}

	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	CMap* map = circuit->GetMap();
	CCircuitDef* geoDef = geoDefs.GetFirstDef();
	const CEnergyData::Geos& geos = circuit->GetEnergyManager()->GetSpots();
	float minDistSq = std::numeric_limits<float>::max();
	int index = -1;
	for (unsigned i = 0; i < geoSpots.size(); ++i) {
		const float distSq = geos[i].SqDistance2D(position);
		if (IsOpenGeoSpot(i) && (minDistSq > distSq)
			&& !terrainMgr->IsZoneAlly(geos[i]) && terrainMgr->CanBeBuiltAtSafe(geoDef, geos[i])
			&& map->IsPossibleToBuildAt(geoDef->GetDef(), geos[i], UNIT_NO_FACING))  // lazy check for allies
		{
			minDistSq = distSq;
			index = i;
		}
	}
	if (index == -1) {
		return nullptr;
	}

	float metalIncome = GetAvgMetalIncome();
	const float energyIncome = GetAvgEnergyIncome();
	metalIncome = std::min(metalIncome, energyIncome) * energyFactor;
	const float maxCostM = metalIncome * builderMgr->GetGoalExecTime();
	const float maxCostE = energyIncome * builderMgr->GetGoalExecTime();

	const AIFloat3& pos = geos[index];
	const int frame = circuit->GetLastFrame();
	geoDef = geoDefs.GetBestDef([frame, terrainMgr, &pos, maxCostM, maxCostE](CCircuitDef* cdef, const SGeoExt& data) {
		return cdef->IsAvailable(frame) && (cdef->GetCostM() < maxCostM) && (cdef->GetCostE() < maxCostE)
				&& terrainMgr->CanBeBuiltAt(cdef, pos);
	});
	if (geoDef == nullptr) {
		return nullptr;
	}

	return builderMgr->Enqueue(TaskB::Spot(IBuilderTask::BuildType::GEO, IBuilderTask::Priority::NORMAL, geoDef, pos, index));
}

IBuilderTask* CEconomyManager::UpdateFactoryTasks(const AIFloat3& position, CCircuitUnit* unit)
{
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	// [FAC UNSTICK] the flag is only cleared when an energy job ends; with no energy job queued it would block
	// factory and nano jobs for the rest of the game. Clear it so the checks below run again (they re-set it if needed).
	if (isEnergyRequired && builderMgr->GetTasks(IBuilderTask::BuildType::ENERGY).empty()
		&& (!BarbOff(circuit, "BARB_NO_FAC_UNSTICK")))  // A/B switch - REMOVE BEFORE UPSTREAM
	{
		isEnergyRequired = false;
		static std::map<int, int> unstickLog;  // [UNSTICK LOG] ai -> count, test-only
		const int n = ++unstickLog[circuit->GetSkirmishAIId()];
		if ((n <= 3) || (n % 50 == 0)) {
			circuit->LOG("[UNSTICK LOG] ai=%d min=%d count=%d factories=%d", circuit->GetSkirmishAIId(),
					circuit->GetLastFrame() / (FRAMES_PER_SEC * 60), n, circuit->GetFactoryManager()->GetFactoryCount());
		}
	}
	if (isEnergyRequired && (circuit->GetFactoryManager()->GetFactoryCount() == 0)  // [START FAC] batch18l
		&& (circuit->GetLastFrame() > FRAMES_PER_SEC * BarbEnvF("BARB_START_FAC_SEC", 75.f)) && !BarbOff(circuit, "BARB_NO_START_FAC")
		&& (GetEnergyCur() >= 0.8f * GetEnergyStore()) && (GetMetalCur() >= 0.5f * GetMetalStore()))  // the bank is there
	{
		isEnergyRequired = false;  // the energy request must not block the first factory (stored resources pay for it)
		static std::map<int, int> startFacLog;  // test-only - REMOVE BEFORE UPSTREAM
		const int f = circuit->GetLastFrame();
		int& lf = startFacLog[circuit->GetSkirmishAIId()];
		if (f - lf >= FRAMES_PER_SEC * 30) {
			lf = f;
			circuit->LOG("[START FAC] ai=%d t=%d:%02d no factory yet: energy request cleared (mCur=%.0f eCur=%.0f energyJobs=%d)",
					circuit->GetSkirmishAIId(), f / 1800, (f / 30) % 60, GetMetalCur(), GetEnergyCur(),
					(int)builderMgr->GetTasks(IBuilderTask::BuildType::ENERGY).size());
		}
	}
	if (!builderMgr->CanEnqueueTask(64) || isEnergyRequired) {
		return nullptr;
	}

	/*
	 * check air pads
	 */

	{
		IBuilderTask* task = nullptr;
		if (CheckAirpadRequired(position, unit, task)) {
			return task;
		}
	}

	/*
	 * check assist
	 */
	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	const bool isSwitchTime = factoryMgr->IsSwitchTime();
	const bool isBpShort = BarbBpShort(circuit, builderMgr->GetTasks(IBuilderTask::BuildType::NANO).size());  // [BP TARGET]
	if (!isSwitchTime || (isBpShort && BarbHasT2(circuit))) {  // [BP TARGET T2 FIRST] T2 lab before nanos
		IBuilderTask* task = nullptr;
		// [BP TARGET] during a factory switch, only stop here if a nano was actually queued
		if (CheckAssistRequired(position, unit, task) && (!isSwitchTime || (task != nullptr))) {
			return task;
		}
	}

	/*
	 * check factory
	 */
	if (!builderMgr->GetTasks(IBuilderTask::BuildType::FACTORY).empty()) {
		return nullptr;
	}

	const bool isStart = (factoryMgr->GetFactoryCount() == 0);
	if ((factoryTask == nullptr) && (PickNextFactory(position, isStart) == nullptr)) {
		return nullptr;
	}
	CCircuitDef* facDef = factoryTask->GetBuildDef();
	CCircuitDef* reprDef = factoryTask->GetReprDef();

	/*
	 * check metal and energy levels
	 */
//	const float metalIncome = std::min(GetAvgMetalIncome(), GetAvgEnergyIncome());  // FIXME: ZK
	float miRequire;
	float eiRequire;
	if (isStart && (unit != nullptr)) {
		const float startBuildTime = facDef->GetBuildTime() / unit->GetCircuitDef()->GetWorkerTime();
		miRequire = facDef->GetCostM() / startBuildTime * 0.25f;
		eiRequire = facDef->GetCostE() / startBuildTime;  // * 0.85f;
	} else {
		const float buildTime = reprDef->GetBuildTime() / facDef->GetWorkerTime();
		miRequire = reprDef->GetCostM() / buildTime * factoryMgr->GetNewFacModM();
		eiRequire = reprDef->GetCostE() / buildTime * factoryMgr->GetNewFacModE();
	}
	eiRequire += facDef->GetUpkeepE();
	const float metalFactor = GetAvgMetalIncome() - miRequire/* - builderMgr->GetBuildPower() * 0.2f*/;
	const float engyFactor = (GetAvgEnergyIncome() - eiRequire) * GetEcoEM()/* - builderMgr->GetBuildPower() * 0.2f*/;
	const int nanoQueued = builderMgr->GetTasks(IBuilderTask::BuildType::NANO).size();
	const float factoryPower = factoryMgr->GetMetalRequire() * factoryMgr->GetFacModM() + nanoQueued * factoryMgr->GetAssistSpeed();
	const float energyPower = factoryMgr->GetEnergyRequire() * factoryMgr->GetFacModE() * GetEcoEM() + nanoQueued * factoryMgr->GetAssistSpeed();
	// [FAC REBUILD] no factory left after minute 3: if stored resources pay for it, build now instead of waiting for income
	const bool isRebuild = isStart && (circuit->GetLastFrame() > FRAMES_PER_SEC * 30)  // [FAC START] was 180 s
		&& (GetMetalCur() >= facDef->GetCostM())
		&& (GetEnergyCur() >= std::min(facDef->GetCostE(), GetEnergyStore() * 0.9f))
		&& (!BarbOff(circuit, "BARB_NO_FAC_REBUILD"));  // A/B switch - REMOVE BEFORE UPSTREAM
	if (isRebuild) {
		static std::map<int, int> rebuildLog;  // [REBUILD LOG] test-only
		if (++rebuildLog[circuit->GetSkirmishAIId()] <= 3) {
			circuit->LOG("[REBUILD LOG] ai=%d min=%d fac=%s mCur=%.0f eCur=%.0f", circuit->GetSkirmishAIId(),
					circuit->GetLastFrame() / (FRAMES_PER_SEC * 60), facDef->GetDef()->GetName(), GetMetalCur(), GetEnergyCur());
		}
	}
	if (!isRebuild && (metalFactor < factoryPower) && !isSwitchTime && (isStart || (facDef->GetCostM() > GetMetalCur()))) {
		return nullptr;
	}
	if (!isRebuild && ((engyFactor < energyPower) || IsEnergyStalling())) {
		isEnergyRequired = true;  // enough metal, request energy
		BarbESrc(circuit->GetSkirmishAIId(), 2);  // batch18i
		UpdateEnergyTasks(geom::is_valid(position) ? position : circuit->GetSetupManager()->GetBasePos(), unit);

		return nullptr;
	}
	if (!isStart && !circuit->IsSlave() && !factoryMgr->IsSwitchAllowed(facDef)) {
		return nullptr;
	}

	// desired position
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	AIFloat3 buildPos;
	if (factoryTask->IsPlop()) {
		buildPos = -RgtVector;
	} else {
		const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
		const AIFloat3& enemyPos = circuit->GetEnemyManager()->GetEnemyPos();
		float offset = 200.0f;
		if (isStart) {
			buildPos = basePos;
		} else if (facDef->IsRoleSupport()) {
			if (facDef->GetMobileId() < 0) {  // air factory
				buildPos = basePos;
				offset = -200.0f;
			} else {
				int facing;
				buildPos = terrainMgr->GetBusPos(facDef, basePos, facing);
				factoryTask->SetFacing(facing);
				offset = 0.f;
			}
		} else {
			CMetalManager* metalMgr = circuit->GetMetalManager();
			AIFloat3 pos(basePos);
			AIFloat3 center = (pos + enemyPos) * 0.5f;
			float minSqDist = std::numeric_limits<float>::max();
			const CMetalData::Clusters& clusters = metalMgr->GetClusters();
			for (unsigned i = 0; i < clusters.size(); ++i) {
				if (!metalMgr->IsClusterFinished(i)) {
					continue;
				}
				const float sqDist = center.SqDistance2D(clusters[i].position);
				if (minSqDist > sqDist) {
					minSqDist = sqDist;
					pos = clusters[i].position;
				}
			}

			CMetalData::PointPredicate predicate = [this, facDef, terrainMgr, &clusters](const int index) {
				return (clusterInfos[index].factory == nullptr) && !terrainMgr->IsZoneAlly(clusters[index].position)
						&& terrainMgr->CanBeBuiltAtSafe(facDef, clusters[index].position);
			};
			int index = metalMgr->FindNearestCluster(pos, predicate);
			if (index < 0) {
				return nullptr;
			}
			buildPos = clusters[index].position;

			const float sqStartDist = enemyPos.SqDistance2D(basePos);
			const float sqBuildDist = enemyPos.SqDistance2D(buildPos);
			offset = (sqStartDist > sqBuildDist) ? -200.0f : 200.0f;  // std::max(facUDef->GetXSize(), facUDef->GetZSize()) * SQUARE_SIZE;
		}

		if (factoryTask->GetFacing() != UNIT_NO_FACING) {
			factoryTask->SetBuildPos(buildPos);
		} else {
			buildPos.x += (buildPos.x > enemyPos.x) ? -offset : offset;
			buildPos.z += (buildPos.z > enemyPos.z) ? -offset : offset;

			CTerrainManager::CorrectPosition(buildPos);
			buildPos = terrainMgr->GetBuildPosition(reprDef, buildPos);
		}
	}

	{  // batch18o3 [SAFE LAB] also the first factory (its order has no position yet) and the T2 labs placed here
		extern AIFloat3 BarbSafeLabPos(CCircuitAI* circuit, CCircuitDef* facDef, CCircuitDef* reprDef, const AIFloat3& pos);
		const AIFloat3 barbFrom = geom::is_valid(buildPos) ? buildPos : circuit->GetSetupManager()->GetStartPos();
		const AIFloat3 barbTo = BarbSafeLabPos(circuit, facDef, reprDef, barbFrom);
		if (barbTo != barbFrom) {
			buildPos = barbTo;
			if (factoryTask->GetFacing() != UNIT_NO_FACING) {
				factoryTask->SetBuildPos(buildPos);
			}
		}
	}
	factoryTask->SetPosition(buildPos);
	if (factoryTask->IsPlop()

		|| (terrainMgr->CanBeBuiltAtSafe(facDef, buildPos)
			&& ((unit == nullptr) || terrainMgr->CanReachAtSafe(unit, buildPos, unit->GetCircuitDef()->GetBuildDistance()))))
	{
//		if (factoryMgr->GetNoT1FacCount() == 0) {  // FIXME
//			CCircuitUnit* reclFac = factoryMgr->GetClosestFactory(buildPos);
//			if (reclFac != nullptr) {
////				factoryMgr->DisableFactory(reclFac);
//				builderMgr->EnqueueTask(TaskB::Reclaim(IBuilderTask::Priority::NOW, reclFac));
//			}
//		}
		builderMgr->ActivateTask(factoryTask);
		IBuilderTask* task = factoryTask;
		factoryTask = nullptr;
		return task;
	} else {
		delete factoryTask;
		factoryTask = nullptr;
	}

	return nullptr;
}

IBuilderTask* CEconomyManager::UpdateFactoryTasks()
{
	return UpdateFactoryTasks(circuit->GetSetupManager()->GetBasePos());
}

IBuilderTask* CEconomyManager::UpdateStorageTasks()
{
	ZoneScoped;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!builderMgr->CanEnqueueTask(32)) {
		return nullptr;
	}

	if (!builderMgr->GetTasks(IBuilderTask::BuildType::STORE).empty()) {
		return UpdatePylonTasks();
	}

	CCircuitDef* storeDef = nullptr;
	if (storeMDefs.HasAvail()) {
		storeDef = storeMDefs.GetFirstDef();

		if (!storeDef->IsAvailable(circuit->GetLastFrame())
//			|| (GetMetalStore() > 60 * GetAvgMetalIncome())
			|| !IsMetalFull())
		{
			storeDef = nullptr;
		}
	}

	if ((storeDef == nullptr) && storeEDefs.HasAvail()) {
		storeDef = storeEDefs.GetFirstDef();

		if (!storeDef->IsAvailable(circuit->GetLastFrame())
			|| (GetEnergyStore() > 5 * GetAvgEnergyIncome())
			|| IsEnergyEmpty())
		{
			storeDef = nullptr;
		}
	}

	if (storeDef != nullptr) {
		AIFloat3 buildPos = circuit->GetSetupManager()->GetBasePos();
		return builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::STORE,
								   IBuilderTask::Priority::HIGH, storeDef, buildPos));
	}

	return UpdatePylonTasks();
}

IBuilderTask* CEconomyManager::UpdatePylonTasks()
{
	return nullptr;
	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!builderMgr->CanEnqueueTask()) {
		return nullptr;
	}

	const float energyIncome = GetAvgEnergyIncome();
	const float metalIncome = std::min(GetAvgMetalIncome(), energyIncome);
	if (metalIncome < pylonLinkInc) {
		return nullptr;
	}

	const float cost = pylonDef->GetCostM();
	unsigned count = builderMgr->GetBuildPower() / cost * 8 + 1;
	if (builderMgr->GetTasks(IBuilderTask::BuildType::PYLON).size() >= count) {
		return nullptr;
	}

	energyGrid->SetAuthority(circuit);
	energyGrid->Update();

	CCircuitDef* buildDef;
	AIFloat3 buildPos;
	IGridLink* link = energyGrid->GetLinkToBuild(buildDef, buildPos);
	if ((link == nullptr) || (buildDef == nullptr)) {
		return nullptr;
	}

	if (geom::is_valid(buildPos)) {
		IBuilderTask::Priority priority = metalIncome < 40 ? IBuilderTask::Priority::NORMAL : IBuilderTask::Priority::HIGH;
		return builderMgr->Enqueue(TaskB::Pylon(priority, buildDef, buildPos, link, buildDef->GetCostM()));
	} else {
		link->SetValid(false);
		energyGrid->SetForceRebuild(true);
		// TODO: Optimize: when invalid link appears start watchdog gametask
		//       that will traverse invalidLinks vector and enable link on timeout.
		//       When invalidLinks is empty remove watchdog gametask.
		circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([link](CEnergyGrid* energyGrid) {
			link->SetValid(true);
			energyGrid->SetForceRebuild(true);
		}, energyGrid), FRAMES_PER_SEC * 120);
	}

	return nullptr;
}

IBuilderTask* CEconomyManager::CheckMobileAssistRequired(const AIFloat3& position, CCircuitUnit* unit)
{
	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	if (!factoryMgr->IsAssistRequired() || !builderMgr->HasFreeAssists(unit)
		|| factoryMgr->GetTasks().empty() || factoryMgr->GetTasks().front()->GetAssignees().empty())
	{
		return nullptr;
	}
	CRecruitTask* recrTask = factoryMgr->GetTasks().front();
	CCircuitUnit* vip = *recrTask->GetAssignees().begin();
	if (vip->GetPos(circuit->GetLastFrame()).SqDistance2D(position) > SQUARE(600.f)) {
		return nullptr;
	}
	constexpr int SEC = 10;  // are there enough resources for 8-10 seconds?
	CCircuitDef* recrDef = recrTask->GetBuildDef();
	const float buildTime = recrDef->GetBuildTime() / unit->GetCircuitDef()->GetWorkerTime();
	const float miRequire = recrDef->GetCostM() / buildTime;  // + recrTask->GetBuildPowerM();
	const float eiRequire = recrDef->GetCostE() / buildTime;  // + recrTask->GetBuildPowerE();
	if ((metal.current > (metal.pull + miRequire - GetAvgMetalIncome()) * (SEC - 2))
		&& (energy.current > (energy.pull + eiRequire - GetAvgEnergyIncome()) * (SEC - 2)))
	{
		return builderMgr->EnqueueB(TaskB::Guard(IBuilderTask::Priority::HIGH, vip, false, FRAMES_PER_SEC * SEC));
	}
	return nullptr;
}

void CEconomyManager::StartFactoryJob()
{
	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	if ((factoryMgr->GetFactoryCount() == 0) && circuit->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY).empty()) {
		CCircuitUnit* comm = circuit->GetSetupManager()->GetCommander();
		const AIFloat3 pos = (comm != nullptr) ? comm->GetPos(circuit->GetLastFrame()) : AIFloat3(-RgtVector);
		if (!factoryMgr->IsSwitchTime() && (comm != nullptr) && (comm->GetTask()->GetType() == IUnitTask::Type::BUILDER)) {
			IBuilderTask* taskB = static_cast<IBuilderTask*>(comm->GetTask());
			const float maxDist = comm->GetCircuitDef()->GetBuildDistance() + comm->GetCircuitDef()->GetSpeed() * startMexTravel;
			if (taskB->GetPosition().SqDistance2D(pos) > SQUARE(maxDist)) {
				factoryMgr->RaiseSwitchTime();
			}
			// FIXME: Alternative WIP
//			IBuilderTask* taskB = static_cast<IBuilderTask*>(comm->GetTask());
//			const float dist = taskB->GetPosition().distance2D(pos) - comm->GetCircuitDef()->GetBuildDistance();
//			const float moveETA = dist / comm->GetCircuitDef()->GetSpeed();
//			const float moveMetal = GetMetalCur() + GetAvgMetalIncome() * (moveETA + 1);  // 1 seconds - buffer
//			const float store = GetMetalStore();
//			if (moveMetal >= store) {
//				factoryMgr->RaiseSwitchTime();
//			} else {
//				const float buildTime = taskB->GetBuildDef()->GetBuildTime() / comm->GetCircuitDef()->GetWorkerTime();
//				const float pull = GetAvgMetalIncome() * buildTime - taskB->GetBuildDef()->GetCostM();
//				if (moveMetal + pull >= store) {
//					factoryMgr->RaiseSwitchTime();
//				}
//			}
			// FIXME
		}
		IBuilderTask* factoryTask = UpdateFactoryTasks(pos, comm);
		if (factoryTask == nullptr) {
//			if (isEnergyRequired) {
//				if (comm != nullptr) {
//					UpdateEnergyTasks(pos, comm);
//				}
//			}
			return;
		}
//		if (comm != nullptr) {
//			circuit->GetBuilderManager()->AssignTask(comm, factoryTask);
//		}
	}

	CScheduler* scheduler = circuit->GetScheduler().get();
	scheduler->RemoveJob(startFactory);
	startFactory = nullptr;

	const int interval = circuit->GetAllyTeam()->GetSize() * FRAMES_PER_SEC;
	auto update = static_cast<IBuilderTask* (CEconomyManager::*)(void)>(&CEconomyManager::UpdateFactoryTasks);
	scheduler->RunJobEvery(CScheduler::GameJob(update, this),
							interval, circuit->GetSkirmishAIId() + 0 + 10 * interval);
}

CBFactoryTask* CEconomyManager::PickNextFactory(const AIFloat3& position, bool isStart)
{
	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	CCircuitDef* facDef = factoryMgr->GetFactoryToBuild(position, isStart);
	if (facDef == nullptr) {
		return nullptr;
	}
	CCircuitDef* reprDef = factoryMgr->GetRepresenter(facDef);
	if (reprDef == nullptr) {  // identify area to build by factory representatives
		return nullptr;
	}
	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	IBuilderTask::Priority priority = (builderMgr->GetWorkerCount() <= 2)
									  ? IBuilderTask::Priority::NOW
									  : IBuilderTask::Priority::HIGH;
	const bool isPlop = (factoryMgr->GetFactoryCount() <= 0);
	// hold selected facDef - create non-active task
	factoryTask = static_cast<CBFactoryTask*>(builderMgr->Enqueue(TaskB::Factory(priority,
			facDef, -RgtVector, reprDef, SQUARE_SIZE, isPlop, false, FRAMES_PER_SEC * 120)));
	return factoryTask;
}

void CEconomyManager::AddMorphee(CCircuitUnit* unit)
{
	if (!unit->IsUpgradable() || (unit->GetTask()->GetType() == IUnitTask::Type::NIL)) {
		return;
	}
	morphees.insert(unit);
	if (morph == nullptr) {
		morph = CScheduler::GameJob(&CEconomyManager::UpdateMorph, this);
		circuit->GetScheduler()->RunJobEvery(morph, FRAMES_PER_SEC * 10);
	}
}

void CEconomyManager::UpdateMorph()
{
	ZoneScoped;

	if (morphees.empty()) {
		circuit->GetScheduler()->RemoveJob(morph);
		morph = nullptr;
		return;
	}

	const float energyIncome = GetAvgEnergyIncome();
	const float metalIncome = std::min(GetAvgMetalIncome(), energyIncome);
	if ((metalIncome < 10) || !IsExcessed() || !IsMetalFull() || (GetMetalPull() * 0.8f > metalIncome)) {
		return;
	}

	auto it = morphees.begin();
	while (it != morphees.end()) {
		CCircuitUnit* unit = *it;
		if ((unit->GetTask()->GetType() == IUnitTask::Type::PLAYER) ||
			(unit->GetUnit()->GetHealth() < unit->GetUnit()->GetMaxHealth() * 0.8f))
		{
			++it;
		} else {
			unit->Upgrade();  // Morph();
			it = morphees.erase(it);
			break;  // one unit at a time
		}
	}
}

void CEconomyManager::AddFactoryInfo(CCircuitUnit* unit)
{
	const int index = circuit->GetMetalManager()->FindNearestCluster(unit->GetPos(circuit->GetLastFrame()));
	if (index >= 0) {
		clusterInfos[index].factory = unit;
	}
}

void CEconomyManager::DelFactoryInfo(CCircuitUnit* unit)
{
	for (auto& info : clusterInfos) {
		if (info.factory == unit) {
			info.factory = nullptr;
		}
	}
}

bool CEconomyManager::CheckAirpadRequired(const AIFloat3& position, CCircuitUnit* unit, IBuilderTask*& outTask)
{
	outTask = nullptr;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	CMilitaryManager* militaryMgr = circuit->GetMilitaryManager();
	const unsigned airpadFactor = SQUARE((airpadCount + builderMgr->GetTasks(IBuilderTask::BuildType::FACTORY).size() + 1) * 3);
	if (militaryMgr->GetRoleUnits(ROLE_TYPE(AIR)).size() <= airpadFactor) {
		return false;
	}

	const int frame = circuit->GetLastFrame();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	AIFloat3 buildPos = position;
	CCircuitDef* airpadDef = nullptr;
	if (unit == nullptr) {
		airpadDef = airpadDefs.GetBestDef([frame, terrainMgr, &buildPos](CCircuitDef* cdef, const SAirpadExt& data) {
			return cdef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(cdef, buildPos);
		});
	} else {
		const std::vector<CCircuitDef*>& padDefOptions = airpadDefs.GetBuildDefs(unit->GetCircuitDef());
		for (CCircuitDef* apDef : padDefOptions) {
			if (apDef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(apDef, buildPos)) {
				airpadDef = apDef;
				break;
			}
		}
	}
	if (airpadDef == nullptr) {
		return false;
	}

	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	CCircuitDef* bdef;
	if (unit == nullptr) {
		bdef = airpadDef;
		buildPos = factoryMgr->GetClosestHaven(circuit->GetSetupManager()->GetBasePos());
	} else {
		bdef = unit->GetCircuitDef();
		buildPos = factoryMgr->GetClosestHaven(unit);
	}
	if (!geom::is_valid(buildPos)) {
		buildPos = circuit->GetSetupManager()->GetBasePos();
	}
	buildPos = terrainMgr->GetBuildPosition(bdef, buildPos);

	if (terrainMgr->CanBeBuiltAtSafe(airpadDef, buildPos) &&
		((unit == nullptr) || terrainMgr->CanReachAtSafe(unit, buildPos, unit->GetCircuitDef()->GetBuildDistance())))
	{
		outTask = builderMgr->Enqueue(TaskB::Factory(IBuilderTask::Priority::NORMAL, airpadDef, buildPos, nullptr));
		return true;
	}

	return false;
}

bool CEconomyManager::CheckAssistRequired(const AIFloat3& position, CCircuitUnit* unit, IBuilderTask*& outTask)
{
	outTask = nullptr;

	CBuilderManager* builderMgr = circuit->GetBuilderManager();
	const int nanoQueued = builderMgr->GetTasks(IBuilderTask::BuildType::NANO).size();
	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	CCircuitUnit* factory = factoryMgr->NeedUpgrade(nanoQueued);
	if (factory == nullptr) {
		return false;
	}

	const int frame = circuit->GetLastFrame();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	AIFloat3 buildPos = factory->GetPos(frame);
	CCircuitDef* assistDef = assistDefs.GetBestDef([frame, terrainMgr, &buildPos](CCircuitDef* cdef, const SAssistExt& data) {
		return cdef->IsAvailable(frame) && terrainMgr->CanBeBuiltAt(cdef, buildPos);
	});
	if (assistDef == nullptr) {
		return true;
	}

	/*
	 * check metal and energy
	 */
//	const float metalIncome = std::min(GetAvgMetalIncome(), GetAvgEnergyIncome());  // FIXME: ZK
	float miRequire;
	float eiRequire;
	CCircuitDef* facDef = factory->GetCircuitDef();
	CCircuitDef* reprDef = factoryMgr->GetRepresenter(facDef);
	if (reprDef == nullptr) {
		miRequire = assistDef->GetBuildSpeed();
		eiRequire = miRequire / GetEcoEM();
	} else {
		const float buildTime = reprDef->GetBuildTime() / assistDef->GetWorkerTime();
		miRequire = reprDef->GetCostM() / buildTime;
		eiRequire = reprDef->GetCostE() / buildTime;
	}
	miRequire *= factoryMgr->GetNewFacModM();
	eiRequire *= factoryMgr->GetNewFacModE();
	eiRequire += assistDef->GetUpkeepE();
	// FIXME: Mex and other buildings have energy upkeep that's not counted.
	//        It also doesn't count mobile buildpower
	// [BP SURPLUS] metal piling up in storage = factories can't spend it: add build power even if income alone wouldn't justify it
	const bool isMetalFloat = (circuit->GetLastFrame() > FRAMES_PER_SEC * 300) && (GetMetalCur() > GetMetalStore() * 0.5f) && (GetMetalCur() > 600.f) && (!BarbOff(circuit, "BARB_NO_BP_SURPLUS"));  // A/B switch - REMOVE BEFORE UPSTREAM
	const bool isBpShort = BarbBpShort(circuit, nanoQueued);  // [BP TARGET] below the income-based nano target
	if (!isMetalFloat && !isBpShort && (GetAvgMetalIncome() < factoryMgr->GetMetalRequire() * factoryMgr->GetFacModM() + (nanoQueued + 1) * miRequire)) {
		return true;
	}
	if ((GetAvgEnergyIncome() < factoryMgr->GetEnergyRequire() * factoryMgr->GetFacModE() + (nanoQueued + 1) * eiRequire)
		|| IsEnergyStalling())
	{
		isEnergyRequired = true;  // enough metal, request energy
		BarbESrc(circuit->GetSkirmishAIId(), 3);  // batch18i
		UpdateEnergyTasks(position, unit);
		return true;

	}

	// [BP WAVE] metal banked and well short of the nano target: order a whole nano farm at once (human-style).
	// Several builders start it; finished nanos assist the rest (CFactoryManager::CreateAssistTask), so it chains.
	{
		SBarbBp& bw = barbBpCache[circuit->GetSkirmishAIId()];
		const int missing = bw.target - bw.owned - nanoQueued;
		if ((bw.waveGoal == 0) && (missing >= 3) && (frame - bw.waveFrame >= FRAMES_PER_SEC * 90)
			&& (GetMetalCur() >= std::min(GetMetalStore() * 0.6f, assistDef->GetCostM() * 12.f)) && !IsEnergyStalling()  // banked: 60% full, or 12 nanos' worth (big storage)
			&& !BarbOff(circuit, "BARB_NO_BP_WAVE"))  // A/B switch - REMOVE BEFORE UPSTREAM
		{
			const float eSpare = GetAvgEnergyIncome() - factoryMgr->GetEnergyRequire() * factoryMgr->GetFacModE();
			const int nE = (eiRequire > 1.f) ? (int)(eSpare / eiRequire) - nanoQueued : 12;
			const int nM = (int)(GetMetalCur() * 0.9f / std::max(1.f, assistDef->GetCostM()));
			const int n = std::min(std::min(missing, 12), std::min(nE, nM));
			if (n >= 3) {
				// [BP WAVE ROOM] find a compact block that is really free (blocking map), so the farm doesn't scatter.
				// Candidates: behind / left / right of every own factory (never the exit side). Best block wins.
				std::vector<AIFloat3> best;
				const char* bestWhere = "none";
				const float buildDist = (unit != nullptr) ? unit->GetCircuitDef()->GetBuildDistance() : 0.f;
				bool waveAirOnly = false;  // [AIR ENDGAME] farms go next to air plants
				if (circuit->GetEnemyManager()->IsAirEndgame()) {
					for (const auto& kv : circuit->GetTeamUnits()) {
						CCircuitDef* d = kv.second->GetCircuitDef();
						waveAirOnly |= !d->IsMobile() && (factoryMgr->GetFactoryDef(d) != nullptr) && (d->GetMobileId() < 0) && !kv.second->GetUnit()->IsBeingBuilt();
					}
				}
				for (const auto& kv : circuit->GetTeamUnits()) {
					CCircuitUnit* fac = kv.second;
					CCircuitDef* fdef = fac->GetCircuitDef();
					if (fdef->IsMobile() || (factoryMgr->GetFactoryDef(fdef) == nullptr) || fac->GetUnit()->IsBeingBuilt()) {
						continue;
					}
					if (waveAirOnly && (fdef->GetMobileId() >= 0)) {  // [AIR ENDGAME]
						continue;
					}
					const AIFloat3 facPos = fac->GetPos(frame);
					float bx = 0.f, bz = -1.f;  // "behind", the side the single nano uses
					switch (fac->GetUnit()->GetBuildingFacing()) {
						case UNIT_FACING_EAST:  bx = -1.f; bz = 0.f; break;
						case UNIT_FACING_NORTH: bx = 0.f;  bz = 1.f; break;
						case UNIT_FACING_WEST:  bx = 1.f;  bz = 0.f; break;
						default: break;
					}
					const float dirs[3][2] = {{bx, bz}, {-bz, bx}, {bz, -bx}};  // behind, left, right
					static const char* names[3] = {"behind", "left", "right"};
					for (int d = 0; d < 3; ++d) {
						const float dx = dirs[d][0], dz = dirs[d][1];
						std::vector<AIFloat3> spots;
						for (int k = 0; (k < 12) && ((int)spots.size() < n); ++k) {  // 3 rows x 4, 80 elmo spacing
							const float back = 128.f + 80.f * (float)(k / 4);
							const float side = 80.f * ((float)(k % 4) - 1.5f);
							AIFloat3 p(facPos.x + dx * back - dz * side, facPos.y, facPos.z + dz * back + dx * side);
							CTerrainManager::CorrectPosition(p);
							if (!terrainMgr->CanBeBuiltAtSafe(assistDef, p)) {
								continue;
							}
							p = terrainMgr->FindBuildSite(assistDef, p, 16.f, UNIT_FACING_SOUTH);  // really open here?
							if (!geom::is_valid(p) || ((unit != nullptr) && !terrainMgr->CanReachAtSafe(unit, p, buildDist))) {
								continue;
							}
							spots.push_back(p);
						}
						if (spots.size() > best.size()) {
							best = spots;
							bestWhere = names[d];
						}
					}
				}
				const float metalBefore = GetMetalCur();
				if ((int)best.size() < 3) {  // no room: log it (evidence for a reclaim-to-make-room patch), retry later
					bw.waveFrame = frame;
					circuit->LOG("[BP WAVE NOROOM] ai=%d min=%d wanted=%d best=%d owned=%d target=%d metal=%.0f/%.0f",
							circuit->GetSkirmishAIId(), frame / (FRAMES_PER_SEC * 60), n, (int)best.size(), bw.owned,
							bw.target, metalBefore, GetMetalStore());  // test-only
				} else {  // no room -> fall through to the normal single-nano order below
				for (const AIFloat3& p : best) {
					IBuilderTask* t = builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::NANO,
							IBuilderTask::Priority::HIGH, assistDef, p, 0.f, true));  // shake 0: keep the block compact
					if (outTask == nullptr) {
						outTask = t;
					}
				}
				const int queued = best.size();
				bw.waveFrame = frame;
				bw.waveSize = queued;
				bw.waveGoal = bw.owned + nanoQueued + queued;
				circuit->LOG("[BP WAVE LOG] ai=%d min=%d queued=%d of %d (%s) missing=%d nE=%d nM=%d owned=%d target=%d metal=%.0f/%.0f eInc=%.0f",
						circuit->GetSkirmishAIId(), frame / (FRAMES_PER_SEC * 60), queued, n, bestWhere, missing, nE, nM,
						bw.owned, bw.target, metalBefore, GetMetalStore(), GetAvgEnergyIncome());  // test-only
				return true;
				}
			}
		}
	}

	switch (factory->GetUnit()->GetBuildingFacing()) {
		default:
		case UNIT_FACING_SOUTH:
			buildPos.z -= 64.0f;  // def->GetZSize() * SQUARE_SIZE * 2;
			break;
		case UNIT_FACING_EAST:
			buildPos.x -= 64.0f;  // def->GetXSize() * SQUARE_SIZE * 2;
			break;
		case UNIT_FACING_NORTH:
			buildPos.z += 64.0f;  // def->GetZSize() * SQUARE_SIZE * 2;
			break;
		case UNIT_FACING_WEST:
			buildPos.x += 64.0f;  // def->GetXSize() * SQUARE_SIZE * 2;
			break;
	}
	CTerrainManager::CorrectPosition(buildPos);
	CCircuitDef* bdef = (unit == nullptr) ? facDef : unit->GetCircuitDef();
	buildPos = terrainMgr->GetBuildPosition(bdef, buildPos);

	if (terrainMgr->CanBeBuiltAtSafe(assistDef, buildPos)
		&& ((unit == nullptr) || terrainMgr->CanReachAtSafe(unit, buildPos, unit->GetCircuitDef()->GetBuildDistance())))
	{
		outTask = builderMgr->Enqueue(TaskB::Common(IBuilderTask::BuildType::NANO, IBuilderTask::Priority::HIGH,
									  assistDef, buildPos, SQUARE_SIZE * 8, true));
		return true;
	}
	return false;
}

float CEconomyManager::GetStorage(Resource* res)
{
	return economy->GetStorage(res) - HIDDEN_STORAGE;
}

void CEconomyManager::UpdateResourceIncome()
{
	float oddEnergyIncome = circuit->GetTeam()->GetRulesParamFloat("OD_energyIncome", 0.f);
	float oddEnergyChange = circuit->GetTeam()->GetRulesParamFloat("OD_energyChange", 0.f);

	energyIncomes[indexRes] = economy->GetIncome(energyRes) + oddEnergyIncome - std::max(.0f, oddEnergyChange);
	metalIncomes[indexRes] = economy->GetIncome(metalRes) + economy->GetReceived(metalRes);
	++indexRes %= INCOME_SAMPLES;

	metal.income = .0f;
	for (int i = 0; i < INCOME_SAMPLES; i++) {
		metal.income += metalIncomes[i];
	}
	metal.income /= INCOME_SAMPLES;

	energy.income = .0f;
	for (int i = 0; i < INCOME_SAMPLES; i++) {
		energy.income += energyIncomes[i];
	}
	energy.income /= INCOME_SAMPLES;

	metalProduced += metal.income * metalMod;
	metalUsed += economy->GetUsage(metalRes);
}

void CEconomyManager::UpdateEconomy()
{
	ZoneScoped;

	UpdateResourceIncome();

	int ecoFrame = circuit->GetLastFrame();

	/*const float curMetal = */GetMetalCur();
	/*const float storMetal = */GetMetalStore();
	/*const float incMetal = */GetAvgMetalIncome();
	/*const float pullMetal = */GetMetalPull();

	/*const float curEnergy = */GetEnergyCur();
	/*const float storEnergy = */GetEnergyStore();
	/*const float incEnergy = */GetAvgEnergyIncome();
	/*const float pullEnergy = */GetEnergyPull();

	// Update isMetalEmpty, isMetalFull, isEnergyEmpty, isEnergyStalling
	static_cast<CEconomyScript*>(script)->UpdateEconomy();

	if (ecoFrame <= efInfo.startFrame) {
		energyFactor = efInfo.startFactor;
	} else if (ecoFrame >= efInfo.endFrame) {
		energyFactor = efInfo.endFactor;
	} else {
		energyFactor = efInfo.fraction * (ecoFrame - efInfo.startFrame) + efInfo.startFactor;
	}

	if (ecoFrame <= bdInfo.startFrame) {
		buildDelay = bdInfo.startDelay;
	} else if (ecoFrame >= bdInfo.endFrame) {
		buildDelay = bdInfo.endDelay;
	} else {
		buildDelay = int(bdInfo.fraction * (ecoFrame - bdInfo.startFrame)) + bdInfo.startDelay;
	}

	if (mexCount <= mspInfos.front().mex) {
		pullMtoS = mspInfos.front().pull;
	} else if (mexCount >= mspInfos.back().mex) {
		pullMtoS = mspInfos.back().pull;
	} else {
		auto it = std::lower_bound(mspInfos.cbegin(), mspInfos.cend(), mexCount, SPullMtoS());
		const SPullMtoS& mspInfo = *--it;
		pullMtoS = mspInfo.fraction * (mexCount - mspInfo.mex) + mspInfo.pull;
	}
	pullMtoS *= circuit->GetMilitaryManager()->ClampMobileCostRatio();
}

void CEconomyManager::IncPurpose(const CCircuitDef::Id defId)
{
	auto it = purposes.find(defId);
	if (it == purposes.end()) {
		purposes[defId].count = 1;
	} else {
		++it->second.count;
	}
}

void CEconomyManager::DecPurpose(const CCircuitDef::Id defId)
{
	assert(purposes.find(defId) != purposes.end());
	--purposes[defId].count;
}

bool CEconomyManager::HasNoPurpose(const CCircuitDef::Id defId) const
{
	auto it = purposes.find(defId);
	assert(it != purposes.end());
	return (it == purposes.end()) || (it->second.count <= 0);
}

void CEconomyManager::ReclaimOldConvert(const SConvertExt* convertExt)
{
	if (circuit->IsLoadSave() || (reclConvertEff <= 0.f) || (IsEnergyFull() && !IsEnergyStalling())) {
		return;
	}
	float energyNet = GetAvgEnergyIncome() - GetEnergyPull();
	auto ids = circuit->GetCallback()->GetFriendlyUnitIdsIn(circuit->GetSetupManager()->GetMetalBase(), 1000.f, false);
	for (int id : ids) {
		CCircuitUnit* unit = circuit->GetTeamUnit(id);
		if (unit == nullptr) {
			continue;
		}
		CCircuitDef* cdef = unit->GetCircuitDef();
		if (!convertDefs.IsAvail(cdef)) {
			continue;
		}
		auto info = convertDefs.GetAvailInfo(cdef);
		if (convertExt->make > info->make * reclConvertEff) {
			if (!info->isOld) {
				const_cast<SConvertExt*>(info)->isOld = true;
				DecPurpose(cdef->GetId());
			}
		} else {
			if (info->isOld) {
				const_cast<SConvertExt*>(info)->isOld = false;
				IncPurpose(cdef->GetId());
			}
		}
		if (HasNoPurpose(cdef->GetId())) {
			circuit->GetBuilderManager()->Enqueue(TaskB::Reclaim(IUnitTask::Priority::HIGH, unit, FRAMES_PER_SEC * 1200));
			energyNet += convertExt->energyUse;
			if (energyNet > 0) {
				break;
			}
		}
	}
}

void CEconomyManager::ReclaimOldEnergy(const SEnergyExt* energyExt)
{
	float energyIncome = GetAvgEnergyIncome();
	if (circuit->IsLoadSave() || (reclEnergyEff <= 0.f) || (energyIncome < energyExt->cond.energyIncome)) {
		return;
	}
	auto ids = circuit->GetCallback()->GetFriendlyUnitIdsIn(circuit->GetSetupManager()->GetBasePos(), 1000.f, false);
	for (int id : ids) {
		CCircuitUnit* unit = circuit->GetTeamUnit(id);
		if (unit == nullptr) {
			continue;
		}
		CCircuitDef* cdef = unit->GetCircuitDef();
		if (!energyDefs.IsAvail(cdef)) {
			continue;
		}
		auto info = energyDefs.GetAvailInfo(cdef);
		if (energyExt->cond.score > info->cond.score * reclEnergyEff) {
			if (!info->isOld) {
				const_cast<SEnergyExt*>(info)->isOld = true;
				DecPurpose(cdef->GetId());
			}
		} else {
			if (info->isOld) {
				const_cast<SEnergyExt*>(info)->isOld = false;
				IncPurpose(cdef->GetId());
			}
		}
		if (HasNoPurpose(cdef->GetId())) {
			energyIncome -= info->make;
			if (energyIncome < energyExt->cond.energyIncome) {
				break;
			}
			circuit->GetBuilderManager()->Enqueue(TaskB::Reclaim(IUnitTask::Priority::HIGH, unit, FRAMES_PER_SEC * 1200));
		}
	}
}

} // namespace circuit
