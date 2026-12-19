/*
 * EnemyManager.cpp
 *
 *  Created on: Dec 25, 2019
 *      Author: rlcevg
 */

#include "unit/enemy/EnemyManager.h"
#include "unit/enemy/EnemyUnit.h"
#include "map/MapManager.h"
#include "map/InfluenceMap.h"
#include "map/ThreatMap.h"
#include "module/MilitaryManager.h"
#include "scheduler/Scheduler.h"
#include "setup/SetupManager.h"
#include "terrain/TerrainManager.h"
#include "CircuitAI.h"
#include "util/Utils.h"
#include "util/Profiler.h"
#include "json/json.h"
#include "module/EconomyManager.h"  // [AIR ENDGAME]
#include "module/FactoryManager.h"
#include "task/builder/CombatTask.h"
#include "module/BuilderManager.h"  // batch16
#include <set>  // batch16
#include "Log.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "spring/SpringCallback.h"
#include "spring/SpringMap.h"

#include "WrappUnit.h"
#include "Cheats.h"

#include <limits>

namespace circuit {

using namespace springai;
using namespace terrain;

CEnemyManager::CEnemyManager(CCircuitAI* circuit)
		: circuit(circuit)
		, enemyIterator(0)
		, dyingFrame(-1)
		, pGroupData(&groupData0)
		, enemyGroups(groupData0.enemyGroups)
		, minThreatGroupIdx(0)
		, preMaxThreatGroupIdx(0)
		, maxThreatGroupIdx(0)
		, isUpdating(false)
		, enemyMobileCost(0.f)
		, mobileThreat(0.f)
		, staticThreat(0.f)
		, isAreaUpdated(true)
{
	enemyInfos.fill({0.f, 0.f});

	enemyPos = circuit->GetTerrainManager()->GetTerrainCenter();
	enemyGroups.push_back(SEnemyGroup(enemyPos));
}

CEnemyManager::~CEnemyManager()
{
//	for (CEnemyUnit* enemy : enemyDying) {
//		enemy->SetDead();
//	}
//	enemyDying.clear();
	for (CEnemyUnit* enemy : enemyUpdates) {
		if (enemy->IsDead() || enemy->IsDying()) {  // instance is not in enemyUnits
			delete enemy;
		}
	}
//	enemyUpdates.clear();
	for (auto& kv : enemyUnits) {
		delete kv.second;
	}
//	enemyUnits.clear();
	for (CEnemyFake* enemy : enemyFakes) {
		delete enemy;
	}
//	enemyFakes.clear();
}

void CEnemyManager::ApplyAuthority(CCircuitAI* authority)
{
	circuit = authority;

	for (auto& kv : enemyUnits) {
		CEnemyUnit* enemy = kv.second;
		delete enemy->GetUnit();
		enemy->unit = WrappUnit::GetInstance(authority->GetSkirmishAIId(), enemy->GetId());
		if (enemy->GetCircuitDef() != nullptr) {
			enemy->SetCircuitDef(authority->GetCircuitDef(enemy->GetCircuitDef()->GetId()));
		}
	}
	for (CEnemyUnit* enemy : enemyDying) {
		delete enemy->GetUnit();
		enemy->unit = WrappUnit::GetInstance(authority->GetSkirmishAIId(), enemy->GetId());
		if (enemy->GetCircuitDef() != nullptr) {
			enemy->SetCircuitDef(authority->GetCircuitDef(enemy->GetCircuitDef()->GetId()));
		}
	}
	for (CEnemyFake* ef : enemyFakes) {
		if (ef->GetCircuitDef() != nullptr) {
			// NOTE: Can't use CEnemyUnit::SetCircuitDef: unit==nullptr
			ef->data.cdef = authority->GetCircuitDef(ef->GetCircuitDef()->GetId());
		}
	}
}

CEnemyUnit* CEnemyManager::GetEnemyUnit(ICoreUnit::Id unitId) const
{
	auto it = enemyUnits.find(unitId);
	return (it != enemyUnits.end()) ? it->second : nullptr;
}

void CEnemyManager::UpdateEnemyDatas(CQuadField& quadField)
{
//	static std::vector<CEnemyUnit*> batchUpdate;

	if (enemyIterator >= enemyUpdates.size()) {
		enemyIterator = 0;
	}
	if (dyingFrame < circuit->GetLastFrame() - 1) {
		for (CEnemyUnit* enemy : enemyDying) {
			enemy->SetDead();
		}
		enemyDying.clear();
	}

	// stagger the Update's
	// -1 is for threat-draw and k-means frame
	unsigned int n = (enemyUpdates.size() / (THREAT_UPDATE_RATE - 1)) + 1;

	const int maxFrame = circuit->GetLastFrame() - FRAMES_PER_SEC * 60 * 20;
	while ((enemyIterator < enemyUpdates.size()) && (n != 0)) {
		CEnemyUnit* enemy = enemyUpdates[enemyIterator];
		if (enemy->IsDying()) {
			++enemyIterator;
			continue;
		}

		if (enemy->IsDead()) {
			DeleteEnemyUnit(enemy);
			continue;
		}

		int frame = enemy->GetLastSeen();
		if ((frame != -1) && (maxFrame >= frame)) {
			DyingEnemy(enemy);
			++enemyIterator;
			continue;
		}

		if (enemy->IsInRadarOrLOS()) {
			const AIFloat3& pos = enemy->GetUnit()->GetPos();
			if (CTerrainData::IsNotInBounds(pos)) {  // NOTE: Unit id validation. No EnemyDestroyed sometimes apparently
				DyingEnemy(enemy);
				++enemyIterator;
				continue;
			}

			enemy->UpdateInRadarData(pos);
			quadField.MovedEnemyUnit(enemy);

			if (enemy->IsInLOS()) {
				// NOTE: batch-reading hack
//				batchUpdate.push_back(enemy);
				enemy->UpdateInLosData();  // heavy on engine calls
			}
		}

		++enemyIterator;
		--n;
	}

//	if (!circuit->IsCheating()) {
//		// AI knows what units are in los, hence reduce the amount of useless
//		// engine InLos checks for each single param of the enemy unit
//		circuit->GetCheats()->SetEnabled(true);
//	}
//
//	for (CEnemyUnit* enemy : batchUpdate) {
//		enemy->UpdateInLosData();  // heavy on engine calls
//	}
//	batchUpdate.clear();
//
//	if (!circuit->IsCheating()) {
//		circuit->GetCheats()->SetEnabled(false);
//	}
}

void CEnemyManager::PrepareUpdate()
{
	CMapManager* mapMgr = circuit->GetMapManager();

	hostileDatas.clear();
	hostileDatas.reserve(mapMgr->GetHostileUnits().size() + mapMgr->GetEnemyFakes().size());
	for (auto& kv : mapMgr->GetHostileUnits()) {
		CEnemyUnit* e = kv.second;

		if (!mapMgr->HostileInLOS(e)) {
			continue;
		}

		hostileDatas.push_back(e->GetData());
	}

	const int frame = circuit->GetLastFrame();
	std::vector<CEnemyFake*> deadFakes;
	for (CEnemyFake* e : mapMgr->GetEnemyFakes()) {
		if (/*mapMgr->IsInRadar(e->GetPos()) || */mapMgr->IsInLOS(e->GetPos()) || (frame >= e->GetTimeout())) {
			deadFakes.push_back(e);
		} else {
			hostileDatas.push_back(e->GetData());
		}
	}
	for (CEnemyFake* e : deadFakes) {
		circuit->GetAllyTeam()->UnregisterEnemyFake(e);
	}

	peaceDatas.clear();
	peaceDatas.reserve(mapMgr->GetPeaceUnits().size());
	for (auto& kv : mapMgr->GetPeaceUnits()) {
		CEnemyUnit* e = kv.second;

		if (!mapMgr->PeaceInLOS(e)) {
			continue;
		}

		peaceDatas.push_back(e->GetData());
	}
}

void CEnemyManager::EnqueueUpdate()
{
//	if (isUpdating) {
//		return;
//	}
	isUpdating = true;

	circuit->GetScheduler()->RunPriorityJob(CScheduler::WorkJob(&CEnemyManager::Update, this));
}

bool CEnemyManager::UnitInLOS(CEnemyUnit* data)
{
	CCircuitDef::Id unitDefId = circuit->GetCallback()->Unit_GetDefId(data->GetId());
	if (unitDefId == -1) {  // doesn't work with globalLOS
		return false;
	}
	if ((data->GetCircuitDef() == nullptr) || data->GetCircuitDef()->GetId() != unitDefId) {
		return UnitInLOS(data, unitDefId);
	}
	return true;
}

bool CEnemyManager::UnitInLOS(CEnemyUnit* data, CCircuitDef::Id unitDefId)
{
	CCircuitDef* cdef = circuit->GetCircuitDef(unitDefId);
	data->SetCircuitDef(cdef);
	data->SetCost(data->GetUnit()->GetRulesParamFloat("comm_cost", data->GetCost()));
	(cdef->IsIgnore() || (data->GetUnit()->GetRulesParamFloat("ignoredByAI", 0.f) > 0.f)) ? data->SetIgnore() : data->ClearIgnore();
	return !data->IsIgnore();
}

std::pair<CEnemyUnit*, bool> CEnemyManager::RegisterEnemyUnit(ICoreUnit::Id unitId, bool isInLOS)
{
	// NOTE: Authority change issue: EnemyUnit already registered by oldOwner,
	//       may result in consecutive RegisterEnemyUnit call
	CEnemyUnit* data = GetEnemyUnit(unitId);
	if (data != nullptr) {
		if (!isInLOS || UnitInLOS(data)) {
			return std::make_pair(data, true);
		}
		return std::make_pair(nullptr, true);  // error, maybe globalLOS
	}

	Unit* e = WrappUnit::GetInstance(circuit->GetSkirmishAIId(), unitId);
	if (e == nullptr) {
		return std::make_pair(nullptr, true);  // true error
	}
	bool isIgnore = e->GetRulesParamFloat("ignoredByAI", 0.f) > 0.f;

	CCircuitDef* cdef = nullptr;
	if (isInLOS) {
		CCircuitDef::Id unitDefId = circuit->GetCallback()->Unit_GetDefId(unitId);
		if (unitDefId == -1) {  // doesn't work with globalLOS
			delete e;
			return std::make_pair(nullptr, false);
		}
		cdef = circuit->GetCircuitDef(unitDefId);
		isIgnore |= cdef->IsIgnore();
	}
	data = new CEnemyUnit(unitId, e, cdef);  // TODO: Use std::shared_ptr

	enemyUnits[unitId] = data;
	enemyUpdates.push_back(data);

	if (isIgnore) {
		data->SetIgnore();
	}

	return std::make_pair(data, true);
}

CEnemyUnit* CEnemyManager::RegisterEnemyUnit(Unit* e)
{
	const ICoreUnit::Id unitId = e->GetUnitId();
	CEnemyUnit* data = GetEnemyUnit(unitId);
	CCircuitDef::Id unitDefId = circuit->GetCallback()->Unit_GetDefId(unitId);
	bool isIgnore = e->GetRulesParamFloat("ignoredByAI", 0.f) > 0.f;

	if (data != nullptr) {
		if ((data->GetCircuitDef() == nullptr) || data->GetCircuitDef()->GetId() != unitDefId) {
			CCircuitDef* cdef = circuit->GetCircuitDef(unitDefId);
			data->SetCircuitDef(cdef);
			data->SetCost(data->GetUnit()->GetRulesParamFloat("comm_cost", data->GetCost()));
			isIgnore |= cdef->IsIgnore();
		}
		if (isIgnore) {
			data->SetIgnore();
		}
		delete e;
		return data;
	}

	CCircuitDef* cdef = circuit->GetCircuitDefSafe(unitDefId);
	if (cdef != nullptr) {
		isIgnore |= cdef->IsIgnore();
	}
	data = new CEnemyUnit(unitId, e, cdef);

	enemyUnits[unitId] = data;
	enemyUpdates.push_back(data);

	if (isIgnore) {
		data->SetIgnore();
	}

	return data;
}

CEnemyFake* CEnemyManager::RegisterEnemyFake(CCircuitDef::Id unitDefId, const AIFloat3& pos, int timeout)
{
	CEnemyFake* data = new CEnemyFake(circuit->GetCircuitDef(unitDefId), pos, timeout);
	enemyFakes.insert(data);
	return data;
}

void CEnemyManager::UnregisterEnemyFake(CEnemyFake* data)
{
	enemyFakes.erase(data);
	delete data;
}

void CEnemyManager::UnregisterEnemyUnit(CEnemyUnit* data)
{
	enemyUnits.erase(data->GetId());
	data->SetDying();
}

void CEnemyManager::DyingEnemy(CEnemyUnit* enemy, int frame)
{
	dyingFrame = frame;
	DyingEnemy(enemy);
}

void CEnemyManager::DyingEnemy(CEnemyUnit* enemy)
{
	enemyDying.insert(enemy);
	UnregisterEnemyUnit(enemy);
}

void CEnemyManager::DeleteEnemyUnit(CEnemyUnit* data)
{
	enemyUpdates[enemyIterator] = enemyUpdates.back();
	enemyUpdates.pop_back();

	delete data;
}

void CEnemyManager::AddEnemyCost(const CEnemyUnit* e)
{
	if (e->IsIgnore()) {
		return;
	}

	CCircuitDef* cdef = e->GetCircuitDef();
	assert(cdef != nullptr);

	const CCircuitDef::RoleT roleSize = CCircuitDef::GetRoleNames().size();
	for (CCircuitDef::RoleT type = 0; type < roleSize; ++type) {
		if (cdef->IsEnemyRoleAny(CCircuitDef::GetMask(type))) {
			SEnemyInfo& info = enemyInfos[type];
			info.cost   += e->GetCost();
			info.threat += cdef->GetDefThreat();
		}
	}
	if (cdef->IsMobile()) {
		mobileThreat += cdef->GetDefThreat() * initThrMod.inMobile;
		if (e->GetAllyTeam() >= 0) mobileThreatByAlly[e->GetAllyTeam()] += cdef->GetDefThreat() * initThrMod.inMobile;
		enemyMobileCost += e->GetCost();
	} else {
		staticThreat += cdef->GetDefThreat() * initThrMod.inStatic;
		if (e->GetAllyTeam() >= 0) staticThreatByAlly[e->GetAllyTeam()] += cdef->GetDefThreat() * initThrMod.inStatic;
	}
}
void CEnemyManager::DelEnemyCost(const CEnemyUnit* e)
{
	if (e->IsIgnore()) {
		return;
	}

	CCircuitDef* cdef = e->GetCircuitDef();
	assert(cdef != nullptr);

	const CCircuitDef::RoleT roleSize = CCircuitDef::GetRoleNames().size();
	for (CCircuitDef::RoleT type = 0; type < roleSize; ++type) {
		if (cdef->IsEnemyRoleAny(CCircuitDef::GetMask(type))) {
			SEnemyInfo& info = enemyInfos[type];
			info.cost   = std::max(info.cost   - e->GetCost(),      0.f);
			info.threat = std::max(info.threat - cdef->GetDefThreat(), 0.f);
		}
	}
	if (cdef->IsMobile()) {
		mobileThreat = std::max(mobileThreat - cdef->GetDefThreat() * initThrMod.inMobile, 0.f);
		if (e->GetAllyTeam() >= 0) 		{ float& v = mobileThreatByAlly[e->GetAllyTeam()]; v = std::max(v - cdef->GetDefThreat() * initThrMod.inMobile, 0.f); }
		enemyMobileCost = std::max(enemyMobileCost - e->GetCost(), 0.f);
	} else {
		staticThreat = std::max(staticThreat - cdef->GetDefThreat() * initThrMod.inStatic, 0.f);
		if (e->GetAllyTeam() >= 0) 		{ float& v = staticThreatByAlly[e->GetAllyTeam()]; v = std::max(v - cdef->GetDefThreat() * initThrMod.inStatic, 0.f); }
	}
}

void CEnemyManager::UpdateAreaUsers(CCircuitAI* ai)
{
	if (isAreaUpdated) {
		return;
	}
	isAreaUpdated = true;

	enemyAreas.clear();
	CTerrainManager* terrainMgr = ai->GetTerrainManager();
	const std::vector<SMobileType>& mobileTypes = terrainMgr->GetMobileTypes();
	for (const CEnemyManager::SEnemyGroup& group : enemyGroups) {
		const int iS = terrainMgr->GetSectorIndex(group.pos);
		for (const SMobileType& mt : mobileTypes) {
			const SArea* area = mt.sector[iS].area;
			if (area != nullptr) {
				enemyAreas.insert(area);
			}
		}
	}
}

void CEnemyManager::ReadConfig()
{
	const Json::Value& root = circuit->GetSetupManager()->GetConfig();
	const Json::Value& quotas = root["quota"];
	const Json::Value& qthrMod = quotas["thr_mod"];

	initThrMod.inMobile = qthrMod.get("mobile", 1.f).asFloat();
	initThrMod.inStatic = qthrMod.get("static", 0.f).asFloat();

	const Json::Value& aathr = quotas["aa_threat"];
	const float size0 = aathr[0].get((unsigned)0, 8.f).asFloat();
	const float size1 = aathr[1].get((unsigned)0, 24.f).asFloat();
	const float thr0 = aathr[0].get((unsigned)1, 42.f).asFloat();
	const float thr1 = aathr[1].get((unsigned)1, 420.f).asFloat();
	// NOTE: instead of map-area consider min(width, height)
	const float mapSize = (circuit->GetMap()->GetWidth() / 64) * (circuit->GetMap()->GetHeight() / 64);
	maxAAThreat = (thr1 - thr0) / (SQUARE(size1) - SQUARE(size0)) * (mapSize - SQUARE(size0)) + thr0;
}

/*
 * 2d only, ignores y component.
 * @see KAIK/AttackHandler::KMeansIteration for general reference
 */
void CEnemyManager::KMeansIteration()
{
	SGroupData& groupData = *GetNextGroupData();

	// calculate a new K. change the formula to adjust max K, needs to be 1 minimum.
	constexpr int KMEANS_BASE_MAX_K = 32;
	const auto enemySize = hostileDatas.size() + peaceDatas.size();
	int newK = std::min(KMEANS_BASE_MAX_K, 1 + (int)sqrtf(enemySize));

	// change the number of means according to newK
	assert(newK > 0/* && enemyGoups.size() > 0*/);
	// add a new means, just use one of the positions
	AIFloat3 newMeansPosition = hostileDatas.empty()
			? (peaceDatas.empty() ? enemyPos : peaceDatas.begin()->pos)
			: hostileDatas.begin()->pos;
//	newMeansPosition.y = circuit->GetMap()->GetElevationAt(newMeansPosition.x, newMeansPosition.z) + K_MEANS_ELEVATION;
	groupData1.enemyGroups.resize(newK, SEnemyGroup(newMeansPosition));

	// check all positions and assign them to means, complexity n*k for one iteration
	std::vector<int> unitsClosestMeanID(enemySize, -1);
	std::vector<int> numUnitsAssignedToMean(newK, 0);

	{
		int i = 0;
		for (const std::vector<SEnemyData>& datas : {hostileDatas, peaceDatas}) {
			for (const SEnemyData& enemy : datas) {
				float closestDistance = std::numeric_limits<float>::max();
				int closestIndex = -1;

				for (int m = 0; m < newK; m++) {
					const AIFloat3& mean = groupData1.enemyGroups[m].pos;
					float distance = enemy.pos.SqDistance2D(mean);

					if (distance < closestDistance) {
						closestDistance = distance;
						closestIndex = m;
					}
				}

				// position i is closest to the mean at closestIndex
				unitsClosestMeanID[i++] = closestIndex;
				numUnitsAssignedToMean[closestIndex]++;
			}
		}
	}

	// change the means according to which positions are assigned to them
	// use meanAverage for indexes with 0 pos'es assigned
	// make a new means list
//	std::vector<AIFloat3> newMeans(newK, ZeroVector);
	std::vector<SEnemyGroup>& newMeans = groupData1.enemyGroups;
	for (unsigned i = 0; i < newMeans.size(); i++) {
		SEnemyGroup& eg = newMeans[i];
		eg.units.clear();
		eg.units.reserve(numUnitsAssignedToMean[i]);
		eg.pos = ZeroVector;
		std::fill(eg.roleCosts.begin(), eg.roleCosts.end(), 0.f);
		eg.cost = 0.f;
		eg.influence = 0.f;
	}

	{
		int i = 0;
		for (const std::vector<SEnemyData>& datas : {hostileDatas, peaceDatas}) {
			for (const SEnemyData& enemy : datas) {
				int meanIndex = unitsClosestMeanID[i++];
				SEnemyGroup& eg = newMeans[meanIndex];

				// don't divide by 0
				float num = std::max(1, numUnitsAssignedToMean[meanIndex]);
				eg.pos += enemy.pos / num;

				if (!enemy.IsFake()) {
					eg.units.push_back(enemy.id);
				}

				if (enemy.cdef != nullptr) {
					eg.roleCosts[enemy.cdef->GetMainRole()] += enemy.cost;
					if (!enemy.cdef->IsMobile() || enemy.IsInRadarOrLOS()) {
						eg.cost += enemy.cost;
					}
					eg.influence += enemy.influence * (enemy.cdef->IsMobile() ? initThrMod.inMobile : initThrMod.inStatic);
				} else {
					eg.influence += enemy.influence;
				}
			}
		}
	}

	// do a check and see if there are any empty means and set the height
	groupData.enemyPos = ZeroVector;
	std::vector<int> indices(newK);
	for (int i = 0; i < newK; i++) {
		indices[i] = i;
		// if a newmean is unchanged, set it to the new means pos instead of (0, 0, 0)
		if (newMeans[i].pos == ZeroVector) {
			newMeans[i] = SEnemyGroup(newMeansPosition);
		} else {
			// get the proper elevation for the y-coord
//			newMeans[i].pos.y = circuit->GetMap()->GetElevationAt(newMeans[i].pos.x, newMeans[i].pos.z) + K_MEANS_ELEVATION;
		}
		groupData.enemyPos += newMeans[i].pos;
		newMeans[i].vagueMetric = (newMeans[i].influence + 1.f) / (newMeans[i].cost + DIV0_SLACK);
	}
	groupData.enemyPos /= newK;

	std::sort(indices.begin(), indices.end(), [&newMeans](int idxA, int idxB) {
		return newMeans[idxA].influence < newMeans[idxB].influence;
	});
	groupData.minThreatGroupIdx = indices.front();
	groupData.preMaxThreatGroupIdx = indices[std::max(0, newK - 2)];
	groupData.maxThreatGroupIdx = indices.back();

//	return newMeans;
}

void CEnemyManager::Prepare()
{
	groupData1.enemyGroups = groupData0.enemyGroups;
}

std::shared_ptr<IMainJob> CEnemyManager::Update()
{
	ZoneScopedN(__PRETTY_FUNCTION__);

	Prepare();

	KMeansIteration();

	return CScheduler::GameJob(&CEnemyManager::Apply, this);
}

void CEnemyManager::Apply()
{
	SwapBuffers();
	isUpdating = false;
}

void CEnemyManager::SwapBuffers()
{
	pGroupData = GetNextGroupData();
	SGroupData& groupData = *pGroupData.load();
	enemyGroups.swap(groupData1.enemyGroups);  // groupData0.enemyGroups.swap(groupData1.enemyGroups);
	enemyPos = groupData.enemyPos;
	minThreatGroupIdx = groupData.minThreatGroupIdx;
	preMaxThreatGroupIdx = groupData.preMaxThreatGroupIdx;
	maxThreatGroupIdx = groupData.maxThreatGroupIdx;
}

// [AIR ENDGAME] test switch helper (same rules as BarbOff in the managers) - REMOVE BEFORE UPSTREAM
static bool BarbOffEM(const CCircuitAI* c, const char* name)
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

struct SBarbAirEnd { int frame = -100000; bool on = false; bool pause = false; int sinceFrame = 0; int logMin = -1;
	bool hold = false; int nextPlant = 0; };  // batch16
void BarbAirEndStats(CCircuitAI* c, float* kill3, float* lost3, float* leakAgo);  // CircuitAI.cpp batch16
static bool BarbIsT1(CCircuitAI* c, CFactoryManager* fm, const CCircuitDef* d)  // batch16b: T1 = our commander can build it
{
	const std::map<std::string, std::string>& cp = d->GetDef()->GetCustomParams();  // batch16c: unit's own tech level first
	auto it = cp.find("techlevel");
	if (it != cp.end()) {
		return utils::string_to_int(it->second) <= 1;
	}
	const CCircuitDef* comm = c->GetSetupManager()->GetCommChoice();
	return (comm != nullptr) ? comm->CanBuild(d) : fm->IsT1Factory(d);
}
static std::map<int, SBarbAirEnd> barbAirEnd;

// batch17o5b [AIR RESPONSE]
int BarbEndgameLevelPub(CCircuitAI* c);  // CombatTask.cpp
bool BarbCommEscape(CCircuitAI* c, AIFloat3* pos);  // CombatTask.cpp
struct SBarbAirResp {
	int frame = -1000000;
	int signAt = -1000000;
	bool defend = false;
	int nextPlant = 0;
	int onAt = -1000000;  // batch17o5d
	float seen = 0.f, nearAir = 0.f, closeAir = 0.f;  // fixwin: near is a Windows macro
	const char* sign = "none";
};
static std::map<int, SBarbAirResp> barbAirResp;
static bool BarbAirPlantPending(CCircuitAI* c, CFactoryManager* fm)  // batch17o6 [ORDER FIX] air plant queued or being built
{
	for (IBuilderTask* t : c->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY)) {
		if ((t->GetBuildDef() != nullptr) && (t->GetBuildDef()->GetMobileId() < 0)) {
			return true;
		}
	}
	for (const auto& kv : c->GetTeamUnits()) {
		CCircuitDef* cd = kv.second->GetCircuitDef();
		if (!cd->IsMobile() && (cd->GetMobileId() < 0) && (fm->GetFactoryDef(cd) != nullptr) && kv.second->GetUnit()->IsBeingBuilt()) {
			return true;
		}
	}
	return false;
}
static void BarbAirTick(CCircuitAI* c)
{
	SBarbAirResp& r = barbAirResp[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	if (frame - r.frame < FRAMES_PER_SEC * 5) {
		return;
	}
	r.frame = frame;
	if (BarbOffEM(c, "BARB_NO_AIR_RESPONSE")) {
		r.defend = false;
		return;
	}
	CFactoryManager* fm = c->GetFactoryManager();
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	r.seen = r.nearAir = r.closeAir = 0.f;
	const char* sign = nullptr;
	for (const auto& kv : c->GetMapManager()->GetHostileUnits()) {
		const CEnemyUnit* e = kv.second;
		CCircuitDef* d = e->GetCircuitDef();
		if ((d == nullptr) || e->IsDead()) {
			continue;
		}
		if (!d->IsMobile()) {
			if ((d->GetMobileId() < 0) && (fm->GetFactoryDef(d) != nullptr)) {
				sign = "airplant";  // remembered enemy air factory
			}
			continue;
		}
		if (!d->IsAbleToFly() || d->IsBuilder()) {
			continue;
		}
		r.seen += d->GetCostM();
		if (!e->IsInRadarOrLOS()) {
			continue;
		}
		const float dist = e->GetPos().distance2D(base);
		if (dist < 6000.f) {
			r.nearAir += d->GetCostM();
		}
		if (dist < 3000.f) {
			r.closeAir += d->GetCostM();
		}
		if (d->IsAttacker() && !d->IsRoleAA() && !d->IsRoleScout()) {
			sign = d->IsRoleBomber() ? "bomber" : "gunship";
		}
	}
	if (sign != nullptr) {
		r.signAt = frame;
		r.sign = sign;
	}
	CEconomyManager* em = c->GetEconomyManager();
	const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
	const bool recent = (frame - r.signAt < FRAMES_PER_SEC * 180);
	const bool affordable = (em->GetMetalCur() >= 0.15f * em->GetMetalStore())
			|| ((r.closeAir > 0.f) && (em->GetAvgMetalIncome() >= 40.f));  // batch17o5d: starving -> AA towers, not a plant
	const bool homeOk = !hs.rebuild && !((hs.threat > 150.f) && (hs.army < hs.threat));
	const bool was = r.defend;
	const bool fix = !BarbOffEM(c, "BARB_NO_AIRRESP_FIX");  // batch17o6
	const char* mi = getenv("BARB_AIRRESP_MININC");
	const bool incomeOk = !fix || (em->GetAvgMetalIncome() >= ((mi != nullptr) ? (float)atof(mi) : 25.f));  // collapsing: AA towers
	r.defend = recent && affordable && incomeOk && (homeOk || (r.closeAir > 0.f));  // bombers over the base: fighters ARE the defence
	if (was && !r.defend && recent && homeOk && (frame - r.onAt < FRAMES_PER_SEC * 90)) {
		r.defend = true;  // batch17o5d: hold at least 90s
	}
	if (fix && was && !r.defend && recent && incomeOk && (homeOk || (r.closeAir > 0.f))) {
		r.defend = true;  // batch17o6: a dry bank doesn't switch it off; it stays on while air was seen in the last 3 min
	}
	if (r.defend && !was) {
		r.onAt = frame;
	}
	if (r.defend != was) {
		c->LOG("[AIR RESPONSE] ai=%d t=%d:%02d DEFEND %s sign=%s seen=%.0f near=%.0f close=%.0f income=%.0f metal=%.0f/%.0f home=%s",
				c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, r.defend ? "ON" : "OFF", r.sign, r.seen, r.nearAir, r.closeAir,
				em->GetAvgMetalIncome(), em->GetMetalCur(), em->GetMetalStore(), homeOk ? "ok" : "threat");
	}
	if (!r.defend || (frame < r.nextPlant)) {
		return;
	}
	int airFacs = 0;
	std::set<CCircuitDef*> builders;
	for (const auto& kv : c->GetTeamUnits()) {
		CCircuitDef* cd = kv.second->GetCircuitDef();
		if (cd->IsMobile()) {
			if (cd->IsBuilder()) {
				builders.insert(cd);
			}
		} else if ((cd->GetMobileId() < 0) && (fm->GetFactoryDef(cd) != nullptr)) {
			++airFacs;  // finished or still being built
		}
	}
	if (airFacs > 0) {
		return;
	}
	for (IBuilderTask* t : c->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY)) {
		CCircuitDef* bd = t->GetBuildDef();
		if ((bd != nullptr) && (bd->GetMobileId() < 0)) {
			return;  // batch17o5d: an air plant is already queued
		}
	}
	r.nextPlant = frame + FRAMES_PER_SEC * 120;
	CCircuitDef* plant = nullptr;  // cheapest land air plant one of our builders can make
	for (CCircuitDef& d : c->GetCircuitDefs()) {
		if (d.IsMobile() || (d.GetMobileId() >= 0) || !d.IsAvailable(frame) || (fm->GetFactoryDef(&d) == nullptr)
			|| (d.GetDef()->GetMinWaterDepth() > 0.f) || ((plant != nullptr) && (d.GetCostM() >= plant->GetCostM())))
		{
			continue;
		}
		for (CCircuitDef* b : builders) {
			if (b->CanBuild(&d)) {
				plant = &d;
				break;
			}
		}
	}
	if (plant == nullptr) {
		return;
	}
	CCircuitDef* repr = fm->GetRepresenter(plant);
	c->GetBuilderManager()->Enqueue(TaskB::Factory(fix ? IBuilderTask::Priority::NOW : IBuilderTask::Priority::HIGH, plant, base,
			(repr != nullptr) ? repr : plant));  // batch17o6 NOW: HIGH jobs are skipped while metal isn't in excess
	const std::string pn(plant->GetDef()->GetName());
	c->LOG("[AIR RESPONSE] ai=%d t=%d:%02d PLANT %s ordered (sign=%s seen=%.0f)", c->GetSkirmishAIId(), frame / 1800,
			frame % 1800 / 30, pn.c_str(), r.sign, r.seen);
}
// batch17u [NUKE] [SHIELD]
static bool BarbNameIn(const CCircuitDef* d, std::initializer_list<const char*> names)
{
	const char* n = d->GetDef()->GetName();
	for (const char* s : names) {
		if (strcmp(n, s) == 0) {
			return true;
		}
	}
	return false;
}
static void BarbNukeTick(CCircuitAI* c)
{
	struct SNuke { int frame = -1000000; int lastLog = -1000000; };
	static std::map<int, SNuke> nukes;
	SNuke& nk = nukes[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	if ((frame - nk.frame < FRAMES_PER_SEC * 10) || (frame < FRAMES_PER_SEC * 60 * 12) || BarbOffEM(c, "BARB_NO_NUKE_PKG")) {
		return;
	}
	nk.frame = frame;
	static const std::initializer_list<const char*> SILO = {"armsilo", "corsilo"};
	static const std::initializer_list<const char*> AMD = {"armamd", "corfmd"};
	static const std::initializer_list<const char*> SHIELD = {"armgate", "corgate"};
	static const std::initializer_list<const char*> LRPC = {"armbrtha", "corint", "armvulc", "corbuzz"};
	int enemySilo = 0, enemyLrpc = 0;
	for (const auto& kv : c->GetMapManager()->GetHostileUnits()) {
		const CEnemyUnit* e = kv.second;
		const CCircuitDef* d = e->GetCircuitDef();
		if ((d == nullptr) || e->IsDead() || d->IsMobile()) {
			continue;
		}
		if (BarbNameIn(d, SILO)) {
			++enemySilo;
		} else if (BarbNameIn(d, LRPC)) {
			++enemyLrpc;
		}
	}
	int ownSilo = 0, ownAmd = 0, ownShield = 0, nanos = 0;
	AIFloat3 nanoC(0.f, 0.f, 0.f);
	for (const auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if ((d == nullptr) || d->IsMobile()) {
			continue;
		}
		if (BarbNameIn(d, SILO)) { ++ownSilo; }
		else if (BarbNameIn(d, AMD)) { ++ownAmd; }
		else if (BarbNameIn(d, SHIELD)) { ++ownShield; }
		else if (d->IsBuilder() && (c->GetFactoryManager()->GetFactoryDef(d) == nullptr)) {  // nano turret
			const AIFloat3 p = kv.second->GetPos(frame);
			nanoC.x += p.x;
			nanoC.z += p.z;
			++nanos;
		}
	}
	CBuilderManager* bm = c->GetBuilderManager();
	auto queued = [bm](std::initializer_list<const char*> names) {
		for (auto type : {IBuilderTask::BuildType::BIG_GUN, IBuilderTask::BuildType::DEFENCE}) {
			for (IBuilderTask* t : bm->GetTasks(type)) {
				if ((t->GetBuildDef() != nullptr) && BarbNameIn(t->GetBuildDef(), names)) {
					return true;
				}
			}
		}
		return false;
	};
	auto pickDef = [c, frame](std::initializer_list<const char*> names) -> CCircuitDef* {
		for (const char* n : names) {
			CCircuitDef* d = c->GetCircuitDef(n);
			if ((d != nullptr) && d->IsAvailable(frame)) {
				for (const auto& kv : c->GetTeamUnits()) {  // one of our builders must be able to make it
					CCircuitDef* b = kv.second->GetCircuitDef();
					if (b->IsMobile() && b->IsBuilder() && b->CanBuild(d)) {
						return d;
					}
				}
			}
		}
		return nullptr;
	};
	CEconomyManager* em = c->GetEconomyManager();
	const float income = em->GetAvgMetalIncome();
	const float eIncome = em->GetAvgEnergyIncome();
	const float minute = frame / (FRAMES_PER_SEC * 60.f);
	const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
	const bool homeOk = !hs.rebuild && !((hs.threat > 150.f) && (hs.army < hs.threat));
	const bool money = (em->GetMetalCur() >= 0.2f * em->GetMetalStore()) || (income >= 80.f);
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	const AIFloat3 core = (nanos > 0) ? AIFloat3(nanoC.x / nanos, base.y, nanoC.z / nanos) : base;
	const int lvl = BarbEndgameLevelPub(c);
	const int wantAmd = (enemySilo >= 2) ? 2 : (enemySilo == 1) ? 1 : ((minute >= 35.f) && (income >= 120.f)) ? 1 : 0;
	const int wantSilo = ((lvl >= 1) && (minute >= 30.f) && (income >= 150.f) && (eIncome >= 3000.f) && (ownAmd >= 1))
			? ((income >= 300.f) ? 2 : 1) : 0;
	const int wantShield = (enemyLrpc > 0) ? ((income >= 200.f) ? 2 : 1) : 0;
	const char* what = nullptr;
	CCircuitDef* def = nullptr;
	IBuilderTask::BuildType type = IBuilderTask::BuildType::DEFENCE;
	AIFloat3 pos = core;
	if (!(homeOk || (enemySilo > 0)) || !money) {
		// home first; an enemy silo still gets its anti-nuke while under pressure
	} else if ((ownAmd < wantAmd) && !queued(AMD) && ((def = pickDef(AMD)) != nullptr)) {
		what = "ANTINUKE";
	} else if ((ownShield < wantShield) && !queued(SHIELD) && ((def = pickDef(SHIELD)) != nullptr)) {
		what = "SHIELD";
	} else if ((ownSilo < wantSilo) && !queued(SILO) && ((def = pickDef(SILO)) != nullptr)) {
		what = "SILO";
		type = IBuilderTask::BuildType::BIG_GUN;
		pos = base;
	}
	const bool barbOfix = !BarbOffEM(c, "BARB_NO_ORDER_FIX");  // batch17o6 [ORDER FIX]
	if ((what != nullptr) && barbOfix) {
		static std::map<int, int> barbPkgLast;
		int& lastOrd = barbPkgLast[c->GetSkirmishAIId()];
		if (frame - lastOrd < FRAMES_PER_SEC * 90) {
			what = nullptr;  // one package order per 90 s: the last one may not show as queued yet
		} else {
			lastOrd = frame;
		}
	}
	if (what != nullptr) {
		const bool urgent = barbOfix && (enemySilo > 0) && (strcmp(what, "ANTINUKE") == 0);  // batch17o6 NOW vs a known silo
		bm->Enqueue(TaskB::Common(type, urgent ? IBuilderTask::Priority::NOW : IBuilderTask::Priority::HIGH, def, pos, SQUARE_SIZE * 16));
		const std::string dn(def->GetDef()->GetName());
		c->LOG("[NUKE PKG] ai=%d t=%d:%02d %s %s ordered (enemySilo=%d enemyLRPC=%d own silo=%d amd=%d shield=%d lvl=%d income=%.0f e=%.0f)",
				c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, what, dn.c_str(), enemySilo, enemyLrpc, ownSilo, ownAmd,
				ownShield, lvl, income, eIncome);
	} else if (frame - nk.lastLog >= FRAMES_PER_SEC * 300) {
		nk.lastLog = frame;
		c->LOG("[NUKE PKG] ai=%d t=%d:%02d status enemySilo=%d enemyLRPC=%d own silo=%d amd=%d shield=%d want %d/%d/%d lvl=%d income=%.0f e=%.0f home=%s",
				c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, enemySilo, enemyLrpc, ownSilo, ownAmd, ownShield,
				wantSilo, wantAmd, wantShield, lvl, income, eIncome, homeOk ? "ok" : "threat");
	}
}

bool BarbAirDefend(CCircuitAI* c)  // used by FactoryManager (fighter mix)
{
	BarbAirTick(c);
	return barbAirResp[c->GetSkirmishAIId()].defend;
}
float BarbAirSeenNow(CCircuitAI* c)
{
	BarbAirTick(c);
	return barbAirResp[c->GetSkirmishAIId()].seen;
}
void BarbAirWallInfo(CCircuitAI* c, float* nearOut, float* closeOut, float* signAge)  // used by the air wall
{
	BarbAirTick(c);
	const SBarbAirResp& r = barbAirResp[c->GetSkirmishAIId()];
	*nearOut = r.nearAir;
	*closeOut = r.closeAir;
	*signAge = (c->GetLastFrame() - r.signAt) / (float)FRAMES_PER_SEC;
}

// [AIR PLANT] batch18m: rich + T2 + holding at home -> a T1 air plant (opens air constructors and the T2 air plant)
static float BarbAirEnvF(const char* key, float def)
{
	const char* v = getenv(key);
	return ((v != nullptr) && (*v != 0)) ? (float)atof(v) : def;
}
static void BarbAirPlantTick(CCircuitAI* c)
{
	struct SAp { int next = 0, nextLog = 0, lastOrder = -1000000, lastOrder2 = -1000000; };  // batch18m3: lastOrder2 = T2

	static std::map<int, SAp> barbAp;
	SAp& s = barbAp[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	if ((frame < s.next) || BarbOffEM(c, "BARB_NO_AIR_PLANT")) {
		return;
	}
	s.next = frame + FRAMES_PER_SEC * 5;
	CFactoryManager* facMgr = c->GetFactoryManager();
	int airPlants = 0;
	int t1AirDone = 0, t2AirAny = 0;  // batch18m3
	bool hasT2 = false;

	std::set<CCircuitDef*> builders;
	for (const auto& kv : c->GetTeamUnits()) {
		CCircuitDef* cd = kv.second->GetCircuitDef();
		if (cd->IsMobile()) {
			if (cd->IsBuilder()) {
				builders.insert(cd);
			}
			continue;
		}
		if (facMgr->GetFactoryDef(cd) == nullptr) {
			continue;
		}
		if (cd->GetMobileId() < 0) {
			++airPlants;  // built or being built
			if (!BarbIsT1(c, facMgr, cd)) {
				++t2AirAny;  // batch18m3
			} else if (!kv.second->GetUnit()->IsBeingBuilt()) {
				++t1AirDone;
			}
		} else if (!kv.second->GetUnit()->IsBeingBuilt() && !BarbIsT1(c, facMgr, cd)) {
			hasT2 = true;
		}
	}
	for (const IBuilderTask* t : c->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY)) {
		if ((t->GetBuildDef() != nullptr) && (t->GetBuildDef()->GetMobileId() < 0)) {
			++airPlants;  // queued
			if (!BarbIsT1(c, facMgr, t->GetBuildDef())) {
				++t2AirAny;  // batch18m3
			}
		}

	}
	const float income = c->GetEconomyManager()->GetAvgMetalIncome();
	const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
	const bool holding = !hs.rebuild && ((hs.threat < 150.f) || (hs.threat <= hs.army));
	const bool timeOk = frame >= FRAMES_PER_SEC * 60 * BarbAirEnvF("BARB_AIR_PLANT_MIN", 12.f);
	const bool incOk = income >= BarbAirEnvF("BARB_AIR_PLANT_INC", 30.f);  // batch18n (18m4): was 40

	const bool paceOk = frame - s.lastOrder >= FRAMES_PER_SEC * 300;
	const bool go = (airPlants == 0) && timeOk && hasT2 && incOk && holding && paceOk;
	if ((frame >= s.nextLog) || go) {  // test-only - REMOVE BEFORE UPSTREAM
		s.nextLog = frame + FRAMES_PER_SEC * 30;
		c->LOG("[AIR PLANT] ai=%d t=%d:%02d airPlants=%d (t1done=%d t2Air=%d) time=%d t2=%d income=%.0f(%d) holding=%d (threat=%.0f army=%.0f rebuild=%d) pace=%d -> %s",
				c->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60, airPlants, t1AirDone, t2AirAny, timeOk ? 1 : 0, hasT2 ? 1 : 0, income, incOk ? 1 : 0,

				holding ? 1 : 0, hs.threat, hs.army, hs.rebuild ? 1 : 0, paceOk ? 1 : 0, go ? "ORDER" : "wait");
	}
	if ((t1AirDone > 0) && (t2AirAny == 0) && incOk && holding && (frame - s.lastOrder2 >= FRAMES_PER_SEC * 240)) {  // batch18m3 T2 air
		CCircuitDef* plant2 = nullptr;  // cheapest land T2 air plant one of our builders can make
		for (CCircuitDef& d : c->GetCircuitDefs()) {
			if (d.IsMobile() || (d.GetMobileId() >= 0) || !d.IsAvailable(frame) || (facMgr->GetFactoryDef(&d) == nullptr)
				|| (d.GetDef()->GetMinWaterDepth() > 0.f) || BarbIsT1(c, facMgr, &d)
				|| ((plant2 != nullptr) && (d.GetCostM() >= plant2->GetCostM())))
			{
				continue;
			}
			for (CCircuitDef* b : builders) {
				if (b->CanBuild(&d)) {
					plant2 = &d;
					break;
				}
			}
		}
		if (plant2 != nullptr) {
			const AIFloat3& base2 = c->GetSetupManager()->GetBasePos();
			CCircuitDef* repr2 = facMgr->GetRepresenter(plant2);
			c->GetBuilderManager()->Enqueue(TaskB::Factory(IBuilderTask::Priority::HIGH, plant2, base2, (repr2 != nullptr) ? repr2 : plant2));
			s.lastOrder2 = frame;
			c->LOG("[AIR PLANT] ai=%d t=%d:%02d ORDERED T2 %s (income %.0f)", c->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60,
					plant2->GetDef()->GetName(), income);
		}
	}
	if (!go) {
		return;
	}
	CCircuitDef* plant = nullptr;  // cheapest land T1 air plant one of our builders can make

	for (CCircuitDef& d : c->GetCircuitDefs()) {
		if (d.IsMobile() || (d.GetMobileId() >= 0) || !d.IsAvailable(frame) || (facMgr->GetFactoryDef(&d) == nullptr)
			|| (d.GetDef()->GetMinWaterDepth() > 0.f) || !BarbIsT1(c, facMgr, &d)
			|| ((plant != nullptr) && (d.GetCostM() >= plant->GetCostM())))
		{
			continue;
		}
		for (CCircuitDef* b : builders) {
			if (b->CanBuild(&d)) {
				plant = &d;
				break;
			}
		}
	}
	if (plant == nullptr) {
		c->LOG("[AIR PLANT] ai=%d t=%d:%02d no T1 air plant our builders can make", c->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60);
		s.lastOrder = frame;
		return;
	}
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	const AIFloat3 centre(c->GetMap()->GetWidth() * SQUARE_SIZE * 0.5f, 0.f, c->GetMap()->GetHeight() * SQUARE_SIZE * 0.5f);
	AIFloat3 away = base - centre;
	away.y = 0.f;
	const float len = std::sqrt(away.x * away.x + away.z * away.z);
	AIFloat3 pos = base;
	if (len > 1.f) {
		pos.x += away.x / len * 350.f;  // behind the base, away from the map centre
		pos.z += away.z / len * 350.f;
	}
	CCircuitDef* repr = facMgr->GetRepresenter(plant);
	c->GetBuilderManager()->Enqueue(TaskB::Factory(IBuilderTask::Priority::HIGH, plant, pos, (repr != nullptr) ? repr : plant));
	s.lastOrder = frame;
	c->LOG("[AIR PLANT] ai=%d t=%d:%02d ORDERED %s at %.0f,%.0f (income %.0f)", c->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60,
			plant->GetDef()->GetName(), pos.x, pos.z, income);
}

// [AIR ENDGAME] Rich AI, T2, safe home, nearest known enemy far away: the game is in its final phase -> air.
bool CEnemyManager::IsAirEndgame() const
{

	SBarbAirEnd& s = barbAirEnd[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	if (frame - s.frame < FRAMES_PER_SEC * 10) {
		return s.on;
	}
	s.frame = frame;
	const bool v2 = !BarbOffEM(circuit, "BARB_NO_AIREND_V2");  // batch16 [AIR END v2]
	const bool barbForce = v2 && BarbOffEM(circuit, "BARB_FORCE_AIREND");  // batch16m test bench: forced on
	BarbAirTick(circuit);  // batch17o5b [AIR RESPONSE] defend mode + plant, independent of the endgame
	BarbAirPlantTick(circuit);  // batch18m [AIR PLANT]

	BarbNukeTick(circuit);  // batch17u [NUKE PKG] anti-nuke / shield / silo
	const char* barbAirAIv = getenv("BARB_AIR_AI");  // batch17o5b test switch: this AI counts as ahead
	const bool barbAirAI = (barbAirAIv != nullptr) && (atoi(barbAirAIv) == circuit->GetSkirmishAIId());
	const bool barbAhead = v2 && !BarbOffEM(circuit, "BARB_NO_AIR_AHEAD") && ((BarbEndgameLevelPub(circuit) >= 1) || barbAirAI);
	const int barbMin = (barbForce || barbAirAI) ? ((getenv("BARB_AIREND_MIN") != nullptr) ? atoi(getenv("BARB_AIREND_MIN")) : 15) : (v2 ? 25 : 30);
	if ((frame < FRAMES_PER_SEC * 60 * barbMin) || BarbOffEM(circuit, "BARB_NO_AIR_ENDGAME")
		|| (!barbForce && !barbAhead && !BarbOffEM(circuit, "BARB_AIR_ENDGAME")))  // batch16s off by default; batch17o5b: on when ahead
	{
		s.on = s.pause = false;
		return false;
	}
	CFactoryManager* facMgr = circuit->GetFactoryManager();
	const float income = circuit->GetEconomyManager()->GetAvgMetalIncome();
	bool hasT2 = false;
	int airFacs = 0, t2Air = 0;  // batch16
	for (const auto& kv : circuit->GetTeamUnits()) {
		CCircuitDef* cd = kv.second->GetCircuitDef();
		if (cd->IsMobile() || (facMgr->GetFactoryDef(cd) == nullptr) || kv.second->GetUnit()->IsBeingBuilt()) {
			continue;
		}
		if (!BarbIsT1(circuit, facMgr, cd)) {  // batch16b
			hasT2 = true;
		}
		if (cd->GetMobileId() < 0) {
			++airFacs;
			t2Air += BarbIsT1(circuit, facMgr, cd) ? 0 : 1;  // batch16b
		}
	}
	const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(circuit);
	const AIFloat3& base = circuit->GetSetupManager()->GetBasePos();
	float nearest = std::numeric_limits<float>::max();
	for (const auto& kv : enemyUnits) {
		const CEnemyUnit* e = kv.second;
		const CCircuitDef* cd = e->GetCircuitDef();
		if (e->IsIgnore() || e->IsDead() || (cd == nullptr) || cd->IsAbleToFly() || (cd->IsMobile() && (cd->GetDefThreat() <= 0.f))) {
			continue;  // aircraft and harmless mobiles (scouts) don't count; remembered buildings do
		}
		nearest = std::min(nearest, base.distance2D(e->GetPos()));
	}
	const float w = circuit->GetMap()->GetWidth() * SQUARE_SIZE;
	const float h = circuit->GetMap()->GetHeight() * SQUARE_SIZE;
	const float diag = std::sqrt(w * w + h * h);
	const bool safe = !hs.rebuild && ((hs.threat < 150.f) || (hs.threat < 0.5f * hs.army));
	const bool was = s.on;
	const bool wasHold = s.hold;
	float kill3 = 0.f, lost3 = 0.f, leakAgo = 1e9f;
	if (v2) {  // batch16 [AIR END v2]: rich, calm, winning - no distance rule
		BarbAirEndStats(circuit, &kill3, &lost3, &leakAgo);
		const bool threat = hs.rebuild || ((hs.threat > 150.f) && (hs.army < hs.threat));
		if (!s.on) {
			s.on = hasT2 && (income >= 120.f) && !threat && (leakAgo > 180.f) && (kill3 >= lost3);
		} else {
			s.on = hs.rebuild ? false : ((frame - s.sinceFrame < FRAMES_PER_SEC * 180)  // batch16c: at least 3 min once on
				|| (hasT2 && (income >= 80.f) && !((lost3 > 2.f * kill3) && (lost3 > 300.f))));
		}
		s.on = s.on || barbForce || (barbAirAI && !threat);  // batch16m; batch17o5b test switch
		if (!barbForce && (threat || BarbCommEscape(circuit, nullptr))) {  // batch17o5b: home first, at once
			s.on = false;
		}
		s.hold = s.on && (threat || (leakAgo < 20.f));
		CEconomyManager* barbEm = circuit->GetEconomyManager();  // batch16b: rich bank -> more T2 air plants (up to 3)
		const bool barbRich = (t2Air < 3) && (barbEm->GetMetalCur() > 0.6f * barbEm->GetMetalStore());
		if (s.on && ((t2Air == 0) || barbRich) && (frame >= s.nextPlant)) {  // make sure there is a T2 air plant
			s.nextPlant = frame + FRAMES_PER_SEC * 120;
			std::set<CCircuitDef*> builders;
			for (const auto& kv : circuit->GetTeamUnits()) {
				CCircuitDef* cd = kv.second->GetCircuitDef();
				if (cd->IsMobile() && cd->IsBuilder()) {
					builders.insert(cd);
				}
			}
			CCircuitDef* best = nullptr;
			for (CCircuitDef& d : circuit->GetCircuitDefs()) {
				if (d.IsMobile() || (d.GetMobileId() >= 0) || !d.IsAvailable(frame) || (facMgr->GetFactoryDef(&d) == nullptr)
					|| (d.GetDef()->GetMinWaterDepth() > 0.f)  // batch16c: no seaplane platforms
					|| BarbIsT1(circuit, facMgr, &d) || ((best != nullptr) && (d.GetCostM() >= best->GetCostM())))
				{
					continue;
				}
				for (CCircuitDef* b : builders) {
					if (b->CanBuild(&d)) {
						best = &d;
						break;
					}
				}
			}
			if (best != nullptr) {
				CCircuitDef* repr = facMgr->GetRepresenter(best);
				circuit->GetBuilderManager()->Enqueue(TaskB::Factory(IBuilderTask::Priority::NOW, best, base,
						(repr != nullptr) ? repr : best));
				const std::string bn(best->GetDef()->GetName());
				circuit->LOG("[AIR END] ai=%d t=%d:%02d PLANT %s ordered (techlevel=%s t2Air=%d %s)", circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, bn.c_str(), (best->GetDef()->GetCustomParams().count("techlevel") ? best->GetDef()->GetCustomParams().at("techlevel").c_str() : "?"), t2Air, (t2Air == 0) ? "none yet" : "bank over 60%");
			} else {  // batch16d: nobody can build a T2 air plant -> get the constructor that can (T1 air con)
				auto conFrom = [&](CCircuitDef* fac) -> CCircuitDef* {  // cheapest builder fac makes that can build a T2 air plant
					CCircuitDef* con = nullptr;
					for (CCircuitDef& o : circuit->GetCircuitDefs()) {
						if (!o.IsMobile() || !o.IsBuilder() || !fac->CanBuild(&o) || !o.IsAvailable(frame)
							|| ((con != nullptr) && (o.GetCostM() >= con->GetCostM())))
						{
							continue;
						}
						for (CCircuitDef& p : circuit->GetCircuitDefs()) {
							if (!p.IsMobile() && (p.GetMobileId() < 0) && o.CanBuild(&p) && (facMgr->GetFactoryDef(&p) != nullptr)
								&& (p.GetDef()->GetMinWaterDepth() <= 0.f) && !BarbIsT1(circuit, facMgr, &p))
							{
								con = &o;
								break;
							}
						}
					}
					return con;
				};
				CCircuitUnit* fac = nullptr;
				CCircuitDef* con = nullptr;
				for (const auto& kv : circuit->GetTeamUnits()) {
					CCircuitDef* cd = kv.second->GetCircuitDef();
					if (cd->IsMobile() || (facMgr->GetFactoryDef(cd) == nullptr) || kv.second->GetUnit()->IsBeingBuilt()) {
						continue;
					}
					CCircuitDef* c = conFrom(cd);
					if ((c != nullptr) && ((con == nullptr) || (c->GetCostM() < con->GetCostM()))) {
						con = c;
						fac = kv.second;
					}
				}
				if (con != nullptr) {
					circuit->GetFactoryManager()->Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::BUILDPOWER,
							CRecruitTask::Priority::NOW, con, fac->GetPos(frame), 64.f));
					s.nextPlant = frame + FRAMES_PER_SEC * 45;
					const std::string cn(con->GetDef()->GetName()), fn(fac->GetCircuitDef()->GetDef()->GetName());
					circuit->LOG("[AIR END] ai=%d t=%d:%02d CONSTRUCTOR %s ordered at %s (no builder can make a T2 air plant)",
							circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, cn.c_str(), fn.c_str());
				} else {  // no factory of ours makes one -> build the (T1) air plant that does
					CCircuitDef* plant = nullptr;
					for (CCircuitDef& d : circuit->GetCircuitDefs()) {
						if (d.IsMobile() || (d.GetMobileId() >= 0) || !d.IsAvailable(frame) || (facMgr->GetFactoryDef(&d) == nullptr)
							|| (d.GetDef()->GetMinWaterDepth() > 0.f) || ((plant != nullptr) && (d.GetCostM() >= plant->GetCostM())))
						{
							continue;
						}
						bool canB = false;
						for (CCircuitDef* b : builders) {
							canB = canB || b->CanBuild(&d);
						}
						if (canB && (conFrom(&d) != nullptr)) {
							plant = &d;
						}
					}
					if ((plant != nullptr) && !BarbOffEM(circuit, "BARB_NO_ORDER_FIX") && BarbAirPlantPending(circuit, facMgr)) {
						// batch17o6: the feeder plant is already queued or under construction - wait for it
					} else if (plant != nullptr) {
						CCircuitDef* repr = facMgr->GetRepresenter(plant);
						circuit->GetBuilderManager()->Enqueue(TaskB::Factory(IBuilderTask::Priority::NOW, plant, base,
								(repr != nullptr) ? repr : plant));
						const std::string pn(plant->GetDef()->GetName());
						circuit->LOG("[AIR END] ai=%d t=%d:%02d FEEDER PLANT %s ordered (to make an air constructor)",
								circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, pn.c_str());
					} else {
						circuit->LOG("[AIR END] ai=%d t=%d:%02d NO-T2-BUILDER (no factory or plant can make one)",
								circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30);
					}
				}
			}
		}
		if (s.on && (t2Air == 0) && !BarbOffEM(circuit, "BARB_NO_ORDER_FIX")) {  // batch17o6 [AIR END CHECK] why no T2 air plant?
			static std::map<int, int> barbChk;
			int& nextChk = barbChk[circuit->GetSkirmishAIId()];
			if (frame >= nextChk) {
				nextChk = frame + FRAMES_PER_SEC * 60;
				int tasks = 0, assigned = 0, started = 0, able = 0, ableBusy = 0;
				std::set<CCircuitDef*> t2Plants;
				for (CCircuitDef& d : circuit->GetCircuitDefs()) {
					if (!d.IsMobile() && (d.GetMobileId() < 0) && (facMgr->GetFactoryDef(&d) != nullptr)
						&& (d.GetDef()->GetMinWaterDepth() <= 0.f) && !BarbIsT1(circuit, facMgr, &d))
					{
						t2Plants.insert(&d);
					}
				}
				for (IBuilderTask* t : circuit->GetBuilderManager()->GetTasks(IBuilderTask::BuildType::FACTORY)) {
					if ((t->GetBuildDef() != nullptr) && (t2Plants.count(t->GetBuildDef()) > 0)) {
						++tasks;
						assigned += (int)t->GetAssignees().size();
						started += (t->GetTarget() != nullptr) ? 1 : 0;
					}
				}
				for (const auto& kv : circuit->GetTeamUnits()) {
					CCircuitDef* cd = kv.second->GetCircuitDef();
					if (!cd->IsMobile() || !cd->IsBuilder()) {
						continue;
					}
					bool can = false;
					for (CCircuitDef* p : t2Plants) {
						can = can || cd->CanBuild(p);
					}
					if (!can) {
						continue;
					}
					++able;
					IUnitTask* ut = kv.second->GetTask();
					if ((ut != nullptr) && (ut->GetType() == IUnitTask::Type::BUILDER)
						&& (static_cast<IBuilderTask*>(ut)->GetBuildType() != IBuilderTask::BuildType::FACTORY))
					{
						++ableBusy;
					}
				}
				CEconomyManager* chkEm = circuit->GetEconomyManager();
				circuit->LOG("[AIR END CHECK] ai=%d t=%d:%02d t2PlantTasks=%d assigned=%d started=%d buildersAble=%d onOtherJobs=%d metal=%.0f/%.0f income=%.0f",
						circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, tasks, assigned, started, able, ableBusy,
						chkEm->GetMetalCur(), chkEm->GetMetalStore(), chkEm->GetAvgMetalIncome());
			}
		}
		if (s.hold != wasHold) {
			circuit->LOG("[AIR END] ai=%d t=%d:%02d HOLD %s", circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30,
					s.hold ? "on (factories resume)" : "off");
		}
	} else if (!s.on) {
		s.on = hasT2 && (income >= 150.f) && safe && (nearest > 0.30f * diag);
	} else {
		s.on = hasT2 && (income >= 100.f) && !hs.rebuild && (hs.threat < hs.army + 150.f) && (nearest > 0.20f * diag);
	}
	s.pause = s.on && (t2Air > 0) && !s.hold && (getenv("BARB_AIREND_PAUSE") != nullptr)  // batch17o5b: no ground pause unless asked
			&& (getenv("BARB_ESCORT_TEST") == nullptr);  // batch17b: air as an add-on in the escort test
	const int min = frame / (FRAMES_PER_SEC * 60);
	if ((s.on != was) || (s.on && (min % 4 == 0) && (min != s.logMin))) {
		s.logMin = min;
		if (s.on && !was) {
			s.sinceFrame = frame;
		}
		circuit->LOG("[AIR ENDGAME LOG] ai=%d min=%d %s income=%.0f nearest=%.0f diag=%.0f t2=%d airFacs=%d t2Air=%d homeThreat=%.0f army=%.0f aa=%.0f kill3=%.0f lost3=%.0f leakAgo=%.0f v2=%d",
				circuit->GetSkirmishAIId(), min, (s.on != was) ? (s.on ? "ON" : "OFF") : "still-on", income,
				(nearest > 1e30f) ? -1.f : nearest, diag, hasT2 ? 1 : 0, airFacs, t2Air, hs.threat, hs.army,
				GetEnemyThreat(ROLE_TYPE(AA)), kill3, lost3, (leakAgo > 1e8f) ? -1.f : leakAgo, v2 ? 1 : 0);  // test-only
	}
	return s.on;
}

bool CEnemyManager::IsAirEndgamePause() const
{
	return IsAirEndgame() && barbAirEnd[circuit->GetSkirmishAIId()].pause;
}

// [AIR ENDGAME] unchanged before the endgame; in the endgame air is used whatever the enemy anti-air
bool CEnemyManager::IsAirValid() const
{
	// [AIR VALID FFA] batch18m2: the anti-air threat is summed over all enemies - compare it per enemy team
	const float aa = GetEnemyThreat(ROLE_TYPE(AA));
	const int teams = std::max(1, circuit->GetEnemyTeamSize());
	const bool ffa = !BarbOffEM(circuit, "BARB_NO_AIR_VALID_FFA");
	const float limit = maxAAThreat * (ffa ? (float)teams : 1.f);
	const bool valid = (aa <= limit) || IsAirEndgame();
	static std::map<int, int> barbAvLog;  // test-only - REMOVE BEFORE UPSTREAM
	const int frame = circuit->GetLastFrame();
	int& nl = barbAvLog[circuit->GetSkirmishAIId()];
	if (frame >= nl) {
		nl = frame + FRAMES_PER_SEC * 30;
		circuit->LOG("[AIR VALID] ai=%d t=%d:%02d enemyAA=%.0f limit=%.0f (%.0f x %d teams) oldValid=%d valid=%d",
				circuit->GetSkirmishAIId(), frame / 1800, (frame / 30) % 60, aa, limit, maxAAThreat, ffa ? teams : 1,
				(aa <= maxAAThreat) ? 1 : 0, valid ? 1 : 0);
	}
	return valid;
}


} // namespace circuit
