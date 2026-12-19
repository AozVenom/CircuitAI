/*
 * FactoryData.cpp
 *
 *  Created on: Dec 8, 2015
 *      Author: rlcevg
 */

#include "unit/FactoryData.h"
#include "module/FactoryManager.h"
#include "module/BuilderManager.h"  // FIXME: only for IsBuilderInArea
#include "module/EconomyManager.h"  // FIXME: only for IsFactoryDefAvail
#include "terrain/TerrainManager.h"
#include "CircuitAI.h"
#include "task/builder/CombatTask.h"  // [NO AIR UNDER THREAT]
#include "util/Utils.h"
#include "json/json.h"
#include "Log.h"

#include <algorithm>
#include <cstdlib>  // [REBUILD LAND]
#include <cstring>  // [REBUILD LAND]
#include <string>  // [REBUILD LAND]

namespace circuit {

using namespace springai;
using namespace terrain;

// [PER-AI SWITCH] test-only: BARB_NO_X=1 -> off for all AIs; BARB_NO_X=ai1 or ai0,ai2 -> off for those AIs - REMOVE BEFORE UPSTREAM
static bool BarbOffFD(const CCircuitAI* c, const char* name)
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

CFactoryData::CFactoryData()
		: choiceNum(0)
{
}

CFactoryData::~CFactoryData()
{
}

CCircuitDef* CFactoryData::GetFactoryToBuild(CCircuitAI* circuit, AIFloat3 position,
											 bool isStart, bool isReset)
{
	std::vector<CCircuitDef::Id> availFacs;
	std::map<CCircuitDef::Id, float> percents;
	std::map<CCircuitDef::Id, float> barbArea;  // [FAC PICK] batch18e2: largest-area percent of each candidate

	CFactoryManager* factoryMgr = circuit->GetFactoryManager();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	SAreaData* areaData = terrainMgr->GetAreaData();
	const std::vector<SImmobileType>& immobileType = areaData->immobileType;
	const std::vector<SMobileType>& mobileType = areaData->mobileType;
	const bool isAirValid = circuit->GetEnemyManager()->IsAirValid();

	std::function<bool (CCircuitDef*)> predicate;
	bool isPosValid = geom::is_valid(position);
//	CTerrainManager::CorrectPosition(position);
	if (isPosValid) {
		CBuilderManager* builderMgr = circuit->GetBuilderManager();
		predicate = [position, builderMgr, terrainMgr, factoryMgr](CCircuitDef* cdef) {
			if (!builderMgr->IsBuilderInArea(cdef, position) || !terrainMgr->CanBeBuiltAtSafe(cdef, position)) {
				return false;
			}
			CCircuitDef* reprDef = factoryMgr->GetRepresenter(cdef);
			if (reprDef == nullptr) {
				return true;
			}
			return terrainMgr->CanBeBuiltAt(reprDef, position);
		};
	} else {
		// FIXME: Make position being valid - a requirement.
		//        As CBFactoryTask::FindBuildSite may fail
		//        with terrainMgr->CanBeBuiltAt(reprDef, p) condition.
		CEconomyManager* economyMgr = circuit->GetEconomyManager();
		predicate = [economyMgr](CCircuitDef* cdef) {
			return economyMgr->IsFactoryDefAvail(cdef);
		};
	}
	const CFactoryManager::FactoryDefs& factoryDefs = factoryMgr->GetFactoryDefs();
	const float lenOffset = factoryMgr->GetLenOffset();
	const float minOffset = factoryMgr->GetMinOffset();
	const float airMapPerc = factoryMgr->GetAirMapPerc();

	const int frame = circuit->GetLastFrame();
	for (const auto& kv : factoryDefs) {
		const CFactoryManager::SFactoryDef& sfac = kv.second;
		const CCircuitDef::Id defId = kv.first;
		CCircuitDef* cdef = circuit->GetCircuitDef(defId);
		if (!cdef->IsAvailable(frame) ||
			!immobileType[cdef->GetImmobileId()].typeUsable ||
//			(buildableFacs.find(sfac.id) == buildableFacs.end()) ||
			!predicate(cdef))
		{
			continue;
		}
		float importance;
		if (isStart) {
			CCircuitDef* bdef = factoryMgr->GetRoleDef(cdef, ROLE_TYPE(BUILDER));
			importance = sfac.startImp * (((bdef != nullptr) && bdef->IsAvailable(frame)) ? 1.f : .1f);
		} else {
			importance = sfac.switchImp;
		}
		if (!isStart && (cdef->GetMobileId() < 0) && circuit->GetEnemyManager()->IsAirEndgame()) {  // [AIR ENDGAME]
			importance = std::max(importance, 1.f);
		}
		if (importance <= .0f) {
			continue;
		}

		SMobileType::Id mtId = cdef->GetMobileId();
		if (((mtId < 0) && isAirValid) ||
			((mtId >= 0) && mobileType[mtId].typeUsable))
		{
			availFacs.push_back(defId);
			const float offset = (float)rand() / RAND_MAX * lenOffset + minOffset;
			const float speedPercent = sfac.mapSpeedPerc;
			const float mapPercent = (mtId < 0) ? airMapPerc : mobileType[mtId].areaLargest->percentOfMap;
			percents[defId] = offset + importance * (mapPercent + speedPercent);
			barbArea[defId] = mapPercent;
		}
	}


	if (availFacs.empty()) {
		return nullptr;
	}
	if (isStart && (frame > FRAMES_PER_SEC * 180) && !BarbOffFD(circuit, "BARB_NO_REBUILD_LAND")) {  // [REBUILD LAND]
		// rebuilding after losing every factory: a shipyard is a poor only-factory while a land factory is possible
		auto isShipyard = [circuit, &mobileType](CCircuitDef::Id facId) {
			const SMobileType::Id mt = circuit->GetCircuitDef(facId)->GetMobileId();
			return (mt >= 0) && (mobileType[mt].maxElevation < 0.f) && !mobileType[mt].canHover;
		};
		if (std::any_of(availFacs.begin(), availFacs.end(), [&isShipyard](CCircuitDef::Id id) { return !isShipyard(id); })) {
			for (CCircuitDef::Id facId : availFacs) {
				if (isShipyard(facId)) {
					percents[facId] -= 1000.f;  // last among equals (choice sorts by count owned, then by this score)
					static std::map<int, int> logMin;  // test-only: one line per AI per minute
					if (logMin[circuit->GetSkirmishAIId()] != frame / (FRAMES_PER_SEC * 60) + 1) {
						logMin[circuit->GetSkirmishAIId()] = frame / (FRAMES_PER_SEC * 60) + 1;
						circuit->LOG("[REBUILD LAND] ai=%d min=%d demoted %s", circuit->GetSkirmishAIId(), frame / (FRAMES_PER_SEC * 60),
								circuit->GetCircuitDef(facId)->GetDef()->GetName());
					}
				}
			}
		}
	}
	{  // [NO AIR UNDER THREAT]
		const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(circuit);
		if (hs.rebuild || ((hs.threat > 150.f) && (hs.army < hs.threat))) {
			for (CCircuitDef::Id facId : availFacs) {
				if (circuit->GetCircuitDef(facId)->GetMobileId() < 0) {
					percents[facId] *= 0.1f;
				}
			}
		}
	}

	if (isStart && (frame < FRAMES_PER_SEC * 300)) {  // [FAC PICK] batch18e2 test-only
		bool noneOwned = true;
		for (const auto& kv : allFactories) {
			if (kv.second.count > 0) {
				noneOwned = false;
			}
		}
		float bestScore = -1e9f;
		for (CCircuitDef::Id facId : availFacs) {
			bestScore = std::max(bestScore, percents[facId]);
		}
		const char* forced = getenv("BARB_BO_FAC");  // test-only drill control - REMOVE BEFORE UPSTREAM
		const char* rule = "score";
		if (noneOwned) {
			for (CCircuitDef::Id facId : availFacs) {
				CCircuitDef* fd = circuit->GetCircuitDef(facId);
				const std::string nm = fd->GetDef()->GetName();
				if ((forced != nullptr) && (*forced != 0)) {
					if (nm == forced) {
						percents[facId] = bestScore + 1000.f;
						rule = "forced";
					}
				}
			}
		}
		static std::map<int, int> logCount;  // test-only: the first few start choices per AI
		if (logCount[circuit->GetSkirmishAIId()]++ < 4) {
			std::string s;
			for (CCircuitDef::Id facId : availFacs) {
				char b[96];
				snprintf(b, sizeof(b), " %s:area=%.0f,score=%.0f", circuit->GetCircuitDef(facId)->GetDef()->GetName(),
						barbArea[facId], percents[facId]);
				s += b;
			}
			circuit->LOG("[FAC PICK] ai=%d f=%d owned=%d rule=%s%s", circuit->GetSkirmishAIId(), frame, noneOwned ? 0 : 1, rule, s.c_str());
		}
	}

	auto cmp = [this, &percents](const CCircuitDef::Id aId, const CCircuitDef::Id bId) {

		if (allFactories[aId].count < allFactories[bId].count) {
			return true;
		} else if (allFactories[aId].count > allFactories[bId].count) {
			return false;
		}
		return percents[aId] > percents[bId];
	};
	std::sort(availFacs.begin(), availFacs.end(), cmp);
	if (!isStart && circuit->GetEnemyManager()->IsAirEndgame()) {  // [AIR ENDGAME] air plants first, T2 air before T1 air
		CFactoryManager* fm = circuit->GetFactoryManager();
		auto rank = [this, circuit, fm](CCircuitDef::Id id) {
			CCircuitDef* d = circuit->GetCircuitDef(id);
			return (d->GetMobileId() >= 0) ? 2 : (fm->IsT1Factory(d) && (this->allFactories[id].count > 0)) ? 1 : 0;
		};
		std::stable_sort(availFacs.begin(), availFacs.end(), [&rank](CCircuitDef::Id a, CCircuitDef::Id b) { return rank(a) < rank(b); });
	}
#if 0
	for (CCircuitDef::Id facId : availFacs) {
		circuit->LOG("%s | %f", circuit->GetCircuitDef(facId)->GetDef()->GetName(), percents[facId]);
	}
#endif

	if (isReset) {
		choiceNum = 0;
	}
	const unsigned int noAirNum = factoryMgr->GetNoAirNum();

	// Don't start with air
	if (((choiceNum++ < noAirNum)/* || (isPosValid && terrainMgr->IsWaterSector(position))*/)
		&& (circuit->GetCircuitDef(availFacs.front())->GetMobileId() < 0))
	{
		for (CCircuitDef::Id facId : availFacs) {
			if (circuit->GetCircuitDef(facId)->GetMobileId() >= 0) {
				std::swap(availFacs.front(), facId);
				break;
			}
		}
	}

	return circuit->GetCircuitDef(availFacs.front());
}

void CFactoryData::AddFactory(const CCircuitDef* cdef)
{
	++allFactories[cdef->GetId()].count;
}

void CFactoryData::DelFactory(const CCircuitDef* cdef)
{
	auto it = allFactories.find(cdef->GetId());
	if (it != allFactories.end()) {
		--it->second.count;
	}
}

} // namespace circuit
