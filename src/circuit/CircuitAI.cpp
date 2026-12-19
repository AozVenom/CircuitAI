/*
 * Circuit.cpp
 *
 *  Created on: Aug 9, 2014
 *      Author: rlcevg
 */

#include "CircuitAI.h"
#include <cstdio>  // [COMM DEATH LOG] - REMOVE BEFORE UPSTREAM
#include <map>  // [RUSH LOG] - REMOVE BEFORE UPSTREAM
#include <string>  // [RUSH LOG] - REMOVE BEFORE UPSTREAM
#include "scheduler/Scheduler.h"
#include "script/ScriptManager.h"
#include "script/InitScript.h"
#include "setup/SetupManager.h"
#include "map/MapManager.h"
#include "map/ThreatMap.h"
#include "module/BuilderManager.h"
#include "module/FactoryManager.h"
#include "module/EconomyManager.h"
#include "module/MilitaryManager.h"
#include "resource/MetalManager.h"
#include "terrain/TerrainManager.h"
#include "terrain/path/PathFinder.h"
#include "task/PlayerTask.h"
#include "unit/CircuitUnit.h"
#include "unit/enemy/EnemyUnit.h"
#include "map/OpponentHeatMap.h"  // batch12 [CONF LOG]
#include "task/builder/CombatTask.h"  // batch12 [CONF LOG]
#include "task/IdleTask.h"  // batch13 [LEAK RESP]
#include "task/fighter/FighterTask.h"  // batch13 [LEAK RESP]
#include "task/static/RecruitTask.h"  // batch14 [LEAK PROD]
#include <algorithm>  // batch13
#include <set>  // batch15
#include "unit/enemy/EnemyManager.h"  // batch16
#include "unit/action/TravelAction.h"  // batch16n
#include "task/fighter/SquadTask.h"  // batch17a
#include "map/InfluenceMap.h"  // batch17o [CLEANUP]
#include <cstdlib>  // batch13
#include <cstring>  // batch13
#include <array>  // batch12
#include <deque>  // batch12
#include <cmath>  // batch12
#include "util/GameAttribute.h"
#include "util/Utils.h"
#include "util/Profiler.h"
#ifdef DEBUG_VIS
#include "map/InfluenceMap.h"
#include "map/ThreatMap.h"
#include "resource/EnergyGrid.h"
#endif  // DEBUG_VIS

#include "spring/SpringCallback.h"
#include "spring/SpringEngine.h"
#include "spring/SpringMap.h"
#include "spring/SpringUnit.h"

#include "AISEvents.h"
#include "AISCommands.h"
#include "Log.h"
#include "Game.h"
#include "Lua.h"
#include "Pathing.h"
#include "Drawer.h"
#include "Economy.h"
#include "Resource.h"
#include "SkirmishAI.h"
#include "WrappUnit.h"
#include "WrappTeam.h"
#include "OptionValues.h"
//#include "Info.h"
#include "Mod.h"
#include "Cheats.h"
//#include "WrappCurrentCommand.h"

#include <fstream>

namespace circuit {

using namespace springai;
using namespace terrain;

// ---- batch12 measuring layer: [LEAK LOG] [CONF LOG] [OPP LOG] - logs only, no behaviour change - REMOVE BEFORE UPSTREAM
int BarbTaskSwitches(int aiId);  // CircuitUnit.cpp
static const float BARB_LEAK_RING = 2000.f;  // a ground raid on buildings/builders this close to base is a leak
static const float BARB_LEAK_JOIN = 900.f;   // hits this close to an open leak belong to it
struct SBarbLeak {
	int id = 0, start = 0, lastHit = 0, hits = 0, resp = -1, owner = -1, raidN = 0, lostN = 0, killN = 0;
	AIFloat3 pos, lastPos;
	float raidPow = 0.f, peakPow = 0.f, speed = 0.f, ownNear = 0.f, ownHome = 0.f, lostV = 0.f, killV = 0.f;
	std::string who;
	std::vector<int> respIds;  // batch13 [LEAK RESP] units sent to this leak
	float respPow = 0.f;
	int respSent = 0, lastOrder = 0;
	bool prodReq = false;  // batch14 [LEAK PROD]
};
struct SBarbScreen {  // batch16k [SCREEN]
	bool cfgLogged = false;
	AIFloat3 to, from;
	int until = -1, lastStart = -FRAMES_PER_SEC * 60, lastOrder = -1, bombers = 0, sentNow = 0;
	int lostN = 0;
	float lostV = 0.f;
	std::vector<int> ids;
};
static std::map<int, SBarbScreen> barbScreen;

struct SBarbAirTrack {  // batch16j [BOMB LOG2]
	std::string tgt = "none";
	AIFloat3 tgtPos;
	int tgtFrame = -1, retreatFrame = -1;
	AIFloat3 retreatPos;
	float retreatHp = 0.f;
};
struct SBarbMeasure {
	std::vector<SBarbLeak> leaks;
	int nextId = 1, lastBaseHit = -1, lastSeenNear = -1, lastSeenAny = -1, nextConf = 0, nextOpp = 0, lastSwitches = 0;
	std::deque<std::pair<int, float>> lost, killed;  // (frame, metal): own losses to enemies, our kills
	int lastProd = -100000, lastPorc = -100000;  // batch14 [LEAK PROD] [LEAK PORC]
	float lastConf = -1.f, prevConf = -1.f;  // batch15 [PROJECT] last two [CONF LOG] readings
	int lastRealLeak = -1, nextAirTally = 0;  // batch16 [AIR END v2]
	bool airEndSeen = false;
	std::set<int> airPre, airIds;  // aircraft that existed before the air endgame / built during it
	float airKillV = 0.f, airLostV = 0.f;
	int airKillN = 0, airLostN = 0;
	std::map<int, std::string> airName;  // batch16e [AIR END MIX] id -> type
	std::map<std::string, std::array<float, 5>> airMix;  // type -> {built, lost, lost metal, kills, kill metal}
	std::map<std::string, std::array<float, 2>> airKillers;  // enemy type that killed them -> {n, metal}
	std::map<int, std::string> airLastWpn;  // batch16f id -> weapon that last hit it
	std::map<int, int> airKillsById;  // batch16i [BOMB LOG] kills per endgame aircraft
	std::map<int, SBarbAirTrack> airTrack;  // batch16j
	std::map<int, std::array<float, 4>> opp;  // enemy allyTeam -> {kills, kill metal, losses, loss metal}
};
static std::map<int, SBarbMeasure> barbMeasure;  // per skirmishAIId (all AIs share the process)

// batch16 [AIR END v2] signals for CEnemyManager::IsAirEndgame(): metal killed / lost in the last 3 min, seconds
// since the last hit of a real leak (1e9 if none yet)
void BarbAirEndStats(CCircuitAI* c, float* kill3, float* lost3, float* leakAgo)
{
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	float k = 0.f, l = 0.f;
	for (auto& p : m.killed) {
		k += (frame - p.first <= FRAMES_PER_SEC * 180) ? p.second : 0.f;
	}
	for (auto& p : m.lost) {
		l += (frame - p.first <= FRAMES_PER_SEC * 180) ? p.second : 0.f;
	}
	*kill3 = k;
	*lost3 = l;
	*leakAgo = (m.lastRealLeak < 0) ? 1e9f : (frame - m.lastRealLeak) / float(FRAMES_PER_SEC);
}

static void BarbAirHit(CCircuitAI* c, CCircuitUnit* unit, CWeaponDef* wd)  // batch16f remember what hit an endgame aircraft
{
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	if ((wd != nullptr) && (m.airIds.count(unit->GetId()) > 0)) {
		m.airLastWpn[unit->GetId()] = std::string(wd->GetDef()->GetName());
	}
}

static void BarbAirEndKill(CCircuitAI* c, int attackerId, CEnemyInfo* e)  // batch16 an air-endgame aircraft killed something
{
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	if (m.airIds.count(attackerId) == 0) {
		return;
	}
	CCircuitDef* d = e->GetCircuitDef();
	m.airKillN++;
	m.airKillV += (d != nullptr) ? d->GetCostM() : 0.f;
	m.airKillsById[attackerId]++;  // batch16i
	std::array<float, 5>& mx = m.airMix[m.airName[attackerId]];  // batch16e
	mx[3] += 1.f;
	mx[4] += (d != nullptr) ? d->GetCostM() : 0.f;
}

// ---- batch15 [PROJECT] state - REMOVE BEFORE UPSTREAM
struct SBarbProject {
	int phase = 0;  // 0 idle, 1 save, 2 build plant, 3 bombers, 4 strike
	int id = 0, start = 0, phaseStart = 0, nextCheck = 0, cooldownUntil = 0, saveLimit = 0, focus = -1, aaAtStart = 0;
	float need = 0.f, target = 0.f, conf = 0.f, bar = 0.5f, killV = 0.f, lostV = 0.f;
	int killN = 0, lostN = 0, plantId = -1;
	CCircuitDef* plantDef = nullptr;
	CCircuitDef* bomberDef = nullptr;
	std::set<int> preBombers, bombers;
	bool hold = false;  // batch15d: base under threat -> ground factories run again
	std::set<int> vets;  // batch15d: every project bomber ever built (lifetime score)
	float vetKillV = 0.f, vetLostV = 0.f;
	int vetKillN = 0, vetLostN = 0, nextTally = 0;
};
static std::map<int, SBarbProject> barbProject;  // per skirmishAIId

static void BarbProjectKill(CCircuitAI* c, int attackerId, CEnemyInfo* e)  // our project bomber killed something
{
	auto it = barbProject.find(c->GetSkirmishAIId());
	if (it == barbProject.end()) {
		return;
	}
	CCircuitDef* d = e->GetCircuitDef();
	const float v = (d != nullptr) ? d->GetCostM() : 0.f;
	if (it->second.vets.count(attackerId) > 0) {  // batch15d lifetime
		it->second.vetKillN++;
		it->second.vetKillV += v;
	}
	if ((it->second.phase < 3) || (it->second.bombers.count(attackerId) == 0)) {
		return;
	}
	it->second.killN++;
	it->second.killV += v;
}

static bool BarbIsArmy(const CCircuitDef* d)
{
	return d->IsMobile() && d->IsAttacker() && !d->IsRoleBuilder() && !d->IsRoleComm();
}

static int BarbGuessOwner(CCircuitAI* c, CEnemyInfo* e, const AIFloat3& pos)
{
	if (e != nullptr) {
		return e->GetAllyTeam();
	}
	COpponentHeatMap* hm = c->GetMapManager()->GetHeatMap();
	if (hm == nullptr) {
		return -1;
	}
	float share = 0.f;
	const int g = hm->GuessOwnerAt(pos, &share, 2);
	return (share >= 0.6f) ? g : -1;
}

static float BarbArmyNear(CCircuitAI* c, const AIFloat3& pos, float r, int frame)
{
	float p = 0.f;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if (BarbIsArmy(d) && (kv.second->GetPos(frame).SqDistance2D(pos) < SQUARE(r))) {
			p += d->GetPower();
		}
	}
	return p;
}

static float BarbRaidNear(CCircuitAI* c, const AIFloat3& pos, float r, int* outN, float* outSpeed)
{
	float p = 0.f, sp = 0.f;
	int n = 0;
	for (int eId : c->GetCallback()->GetEnemyUnitIdsIn(pos, r)) {
		CEnemyInfo* e = c->GetEnemyInfo(eId);
		CCircuitDef* d = (e != nullptr) ? e->GetCircuitDef() : nullptr;
		if ((d == nullptr) || !d->IsMobile() || !d->IsAttacker() || d->IsAbleToFly()) {
			continue;
		}
		p += d->GetPower();
		sp = std::max(sp, d->GetSpeed());
		++n;
	}
	*outN = n;
	*outSpeed = sp;
	return p;
}

static void BarbMeasureHit(CCircuitAI* c, CCircuitUnit* unit, CEnemyInfo* attacker, float wRange)
{
	CCircuitDef* cd = unit->GetCircuitDef();
	if (BarbIsArmy(cd) || (wRange >= 600.f)) {
		return;  // army fights and long-range fire ([SIEGE]) are not leaks
	}
	CCircuitDef* ad = (attacker != nullptr) ? attacker->GetCircuitDef() : nullptr;
	if ((ad != nullptr) && (ad->IsAbleToFly() || !ad->IsMobile())) {
		return;  // air raids and enemy turrets are not ground leaks
	}
	const int frame = c->GetLastFrame();
	const AIFloat3 hit = unit->GetPos(frame);
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	if (hit.SqDistance2D(base) > SQUARE(BARB_LEAK_RING)) {
		return;
	}
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	m.lastBaseHit = frame;
	for (SBarbLeak& l : m.leaks) {
		if ((l.lastPos.SqDistance2D(hit) < SQUARE(BARB_LEAK_JOIN)) || (l.pos.SqDistance2D(hit) < SQUARE(BARB_LEAK_JOIN))) {
			l.lastHit = frame;
			l.lastPos = hit;
			++l.hits;
			return;
		}
	}
	if (m.leaks.size() >= 6) {
		return;
	}
	SBarbLeak l;
	l.id = m.nextId++;
	l.start = l.lastHit = frame;
	l.hits = 1;
	l.pos = l.lastPos = hit;
	l.owner = BarbGuessOwner(c, attacker, (attacker != nullptr) ? attacker->GetPos() : hit);
	l.raidPow = l.peakPow = BarbRaidNear(c, hit, 700.f, &l.raidN, &l.speed);
	l.ownNear = BarbArmyNear(c, hit, 700.f, frame);
	l.ownHome = BarbArmyNear(c, base, BARB_LEAK_RING, frame);
	l.who = (ad != nullptr) ? std::string(ad->GetDef()->GetName()) : std::string("unseen");
	const std::string hitName(cd->GetDef()->GetName());
	c->LOG("[LEAK LOG] ai=%d id=%d t=%d:%02d x=%.0f z=%.0f distBase=%.0f hit=%s attacker=%s owner=%d raid=%d raidPower=%.0f raidSpeed=%.0f ownNear=%.0f ownHome=%.0f",
			c->GetSkirmishAIId(), l.id, frame / 1800, frame % 1800 / 30, hit.x, hit.z, hit.distance2D(base), hitName.c_str(),
			l.who.c_str(), l.owner, l.raidN, l.raidPow, l.speed, l.ownNear, l.ownHome);
	m.leaks.push_back(l);
}

// [HG DEFEND] batch18k3: an enemy on our home ground (behind the base, see CCombatTask::IsHomeGround) opens or
// refreshes a leak there, so [LEAK RESP] sends defenders as for a raid on our buildings
void BarbHomeIntrusion(CCircuitAI* c, const AIFloat3& pos, const char* who)
{
	const int frame = c->GetLastFrame();
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	for (SBarbLeak& l : m.leaks) {
		if ((l.lastPos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN)) || (l.pos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN))) {
			l.lastHit = frame;
			l.lastPos = pos;
			return;
		}
	}
	if (m.leaks.size() >= 6) {
		return;
	}
	SBarbLeak l;
	l.id = m.nextId++;
	l.start = l.lastHit = frame;
	l.hits = 0;
	l.pos = l.lastPos = pos;
	l.owner = -1;
	l.raidPow = l.peakPow = BarbRaidNear(c, pos, 700.f, &l.raidN, &l.speed);
	l.ownNear = BarbArmyNear(c, pos, 700.f, frame);
	l.ownHome = BarbArmyNear(c, base, BARB_LEAK_RING, frame);
	l.who = std::string("hg:") + who;
	c->LOG("[HG DEFEND] ai=%d id=%d t=%d:%02d x=%.0f z=%.0f distBase=%.0f intruder=%s raidPower=%.0f ownNear=%.0f ownHome=%.0f",
			c->GetSkirmishAIId(), l.id, frame / 1800, frame % 1800 / 30, pos.x, pos.z, pos.distance2D(base), who,
			l.raidPow, l.ownNear, l.ownHome);  // test-only - REMOVE BEFORE UPSTREAM
	m.leaks.push_back(l);
}

static void BarbMeasureLoss(CCircuitAI* c, CCircuitUnit* unit, CEnemyInfo* attacker)
{

	const int frame = c->GetLastFrame();
	if ((attacker == nullptr) && ((unit->GetDamagedFrame() < 0) || (frame - unit->GetDamagedFrame() > FRAMES_PER_SEC * 5))) {
		return;  // reclaimed or self-destructed, not lost to an enemy
	}
	CCircuitDef* cd = unit->GetCircuitDef();
	const float v = cd->GetCostM();
	const AIFloat3 pos = unit->GetPos(frame);
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	m.lost.emplace_back(frame, v);
	{  // batch16k [SCREEN] screen losses
		auto sit = barbScreen.find(c->GetSkirmishAIId());
		if ((sit != barbScreen.end()) && (std::find(sit->second.ids.begin(), sit->second.ids.end(), unit->GetId()) != sit->second.ids.end())) {
			sit->second.lostN++;
			sit->second.lostV += v;
		}
	}
	if (m.airIds.count(unit->GetId()) > 0) {  // batch16 [AIR END TALLY]
		m.airLostN++;
		m.airLostV += v;
		std::array<float, 5>& mx = m.airMix[m.airName[unit->GetId()]];  // batch16e
		mx[1] += 1.f;
		mx[2] += v;
		CCircuitDef* ad = (attacker != nullptr) ? attacker->GetCircuitDef() : nullptr;
		const auto lw = m.airLastWpn.find(unit->GetId());  // batch16f unseen attacker -> weapon name
		std::array<float, 2>& kr = m.airKillers[(ad != nullptr) ? std::string(ad->GetDef()->GetName())
				: ((lw != m.airLastWpn.end()) ? ("w:" + lw->second) : std::string("?"))];
		kr[0] += 1.f;
		kr[1] += v;
		if (cd->IsRoleBomber() || (cd->IsAttacker() && !cd->IsRoleAA() && !cd->IsRoleScout() && !cd->IsBuilder())) {  // batch16i [BOMB LOG]
			static const char* ftName[] = {"rally", "guard", "defend", "scout", "raid", "attack", "bomb", "melee", "arty", "aa", "ah", "support", "super"};
			IUnitTask* t = unit->GetTask();
			std::string task = "other", tgt = "none";
			AIFloat3 tPos(-1.f, 0.f, 0.f);
			if ((t != nullptr) && (t->GetType() == IUnitTask::Type::FIGHTER)) {
				IFighterTask* ft = static_cast<IFighterTask*>(t);
				const int fti = static_cast<int>(ft->GetFightType());
				task = ((fti >= 0) && (fti < 13)) ? ftName[fti] : "?";
				CEnemyInfo* te = ft->GetTarget();
				if (te != nullptr) {
					tPos = te->GetPos();
					tgt = (te->GetCircuitDef() != nullptr) ? std::string(te->GetCircuitDef()->GetDef()->GetName()) : std::string("unknown");
				} else if (ft->GetPosition().x >= 0.f) {
					tPos = ft->GetPosition();
					tgt = "area";
				}
			} else if (t != nullptr) {
				task = (t->GetType() == IUnitTask::Type::RETREAT) ? "retreat" : (t->GetType() == IUnitTask::Type::IDLE) ? "idle" : "other";
			}
			const AIFloat3& home = c->GetSetupManager()->GetBasePos();
			const float dT = (tPos.x >= 0.f) ? pos.distance2D(tPos) : -1.f;
			const float dB = pos.distance2D(home);
			const char* phase = ((dT >= 0.f) && (dT < 500.f)) ? "target" : (dB < 1200.f) ? "home" : "route";
			const std::string un(cd->GetDef()->GetName());
			const std::string killer = (ad != nullptr) ? std::string(ad->GetDef()->GetName())
					: ((lw != m.airLastWpn.end()) ? ("w:" + lw->second) : std::string("?"));
			c->LOG("[BOMB LOG] ai=%d t=%d:%02d %s cost=%.0f phase=%s task=%s target=%s dTarget=%.0f dBase=%.0f targetFromBase=%.0f kills=%d killer=%s",
					c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, un.c_str(), v, phase, task.c_str(), tgt.c_str(), dT, dB,
					(tPos.x >= 0.f) ? tPos.distance2D(home) : -1.f, m.airKillsById[unit->GetId()], killer.c_str());
			auto tit = m.airTrack.find(unit->GetId());  // batch16j [BOMB LOG2]
			if (tit != m.airTrack.end()) {
				const SBarbAirTrack& tr = tit->second;
				const bool ret = (tr.retreatFrame >= 0), hasT = (tr.tgtFrame >= 0);
				c->LOG("[BOMB LOG2] ai=%d %s lastTarget=%s lastTargetAgo=%d lastTargetFromBase=%.0f retreat=%d retreatSecs=%d retreatHp=%.0f retreatDBase=%.0f retreatDTarget=%.0f deathDLastTarget=%.0f deathDBase=%.0f",
						c->GetSkirmishAIId(), un.c_str(), tr.tgt.c_str(), hasT ? (frame - tr.tgtFrame) / FRAMES_PER_SEC : -1,
						hasT ? tr.tgtPos.distance2D(home) : -1.f, ret ? 1 : 0, ret ? (frame - tr.retreatFrame) / FRAMES_PER_SEC : -1,
						ret ? tr.retreatHp * 100.f : -1.f, ret ? tr.retreatPos.distance2D(home) : -1.f,
						(ret && hasT) ? tr.retreatPos.distance2D(tr.tgtPos) : -1.f, hasT ? pos.distance2D(tr.tgtPos) : -1.f, dB);
				m.airTrack.erase(tit);
			}
		}
	}
	{  // batch15 [PROJECT] project bomber lost
		auto pit = barbProject.find(c->GetSkirmishAIId());
		if ((pit != barbProject.end()) && (pit->second.bombers.count(unit->GetId()) > 0)) {
			pit->second.lostN++;
			pit->second.lostV += v;
		}
		if ((pit != barbProject.end()) && (pit->second.vets.count(unit->GetId()) > 0)) {  // batch15d lifetime
			pit->second.vetLostN++;
			pit->second.vetLostV += v;
		}
	}
	std::array<float, 4>& r = m.opp[BarbGuessOwner(c, attacker, pos)];
	r[2] += 1.f;
	r[3] += v;
	if (!BarbIsArmy(cd)) {
		for (SBarbLeak& l : m.leaks) {
			if ((l.lastPos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN)) || (l.pos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN))) {
				++l.lostN;
				l.lostV += v;
				break;
			}
		}
	}
}

static void BarbMeasureKill(CCircuitAI* c, CEnemyInfo* e)
{
	CCircuitDef* d = e->GetCircuitDef();
	const float v = (d != nullptr) ? d->GetCostM() : 0.f;
	const AIFloat3 pos = e->GetPos();
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	m.killed.emplace_back(c->GetLastFrame(), v);
	std::array<float, 4>& r = m.opp[e->GetAllyTeam()];
	r[0] += 1.f;
	r[1] += v;
	for (SBarbLeak& l : m.leaks) {
		if ((l.lastPos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN)) || (l.pos.SqDistance2D(pos) < SQUARE(BARB_LEAK_JOIN))) {
			++l.killN;
			l.killV += v;
			break;
		}
	}
}

static bool BarbOffAI(const CCircuitAI* c, const char* name)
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

// [LEAK RESP] batch13: a raid hitting base buildings/builders with none of our army there: send the nearest idle,
// staged (DEFEND) or home raider units - never marching waves - about 1.5x the raid, at least 2 units, at most 12
// per leak and 40% of the army inside the base ring across all leaks.
static bool BarbLeakStale(CCircuitAI* c, const SBarbLeak& l, int frame)  // batch17n [LEAK RESP] our units are near but the raid keeps hitting
{
static std::map<std::pair<int, int>, int> first;
auto it = first.emplace(std::make_pair(c->GetSkirmishAIId(), l.id), frame).first;
const char* v = getenv("BARB_LEAK_STALE");
const int sec = (v != nullptr) ? atoi(v) : 8;
return (sec >= 0) && (frame - it->second > FRAMES_PER_SEC * sec);
}
static void BarbLeakRespond(CCircuitAI* c, SBarbLeak& l, int frame, float raidNow, float homePow, float& usedPow, int& lastProd)
{
	if (((l.ownNear > 0.f) && !BarbLeakStale(c, l, frame)) || (frame - l.lastHit > FRAMES_PER_SEC * 5) || BarbOffAI(c, "BARB_NO_LEAK_RESP")) {
		return;  // a front fight (our army was there), or the raid went quiet
	}
	if (!l.respIds.empty() && (frame - l.lastOrder >= FRAMES_PER_SEC * 5)) {  // follow the raid
		l.lastOrder = frame;
		for (int id : l.respIds) {
			CCircuitUnit* u = c->GetTeamUnit(id);
			if ((u != nullptr) && (u->GetTask()->GetType() == IUnitTask::Type::PLAYER)) {
				TRY_UNIT(c, u,
					u->CmdFightTo(l.lastPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
				)
			}
		}
	}
	const float need = 1.5f * std::max(l.peakPow, raidNow);
	const float cap = 0.4f * homePow;
	auto enough = [&]() {
		return ((l.respPow >= need) && (l.respSent >= 2)) || (l.respSent >= 12) || (usedPow >= cap);
	};
	// [LEAK PROD] batch14: short of ~1.5x the raid -> the factory nearest the raid builds 1-3 raiders now
	// (once per leak, 30 s per AI); [LEAK RESP] sends them while the raid lasts.
	auto requestProd = [&]() {
		if ((l.respPow >= need) || l.prodReq || (frame - lastProd < FRAMES_PER_SEC * 30) || BarbOffAI(c, "BARB_NO_LEAK_PROD")) {
			return;
		}
		l.prodReq = true;
		CFactoryManager* fm = c->GetFactoryManager();
		CCircuitUnit* fac = fm->GetClosestFactory(l.lastPos);
		CCircuitDef* rdef = (fac != nullptr) ? fm->GetRoleDef(fac->GetCircuitDef(), ROLE_TYPE(RAIDER)) : nullptr;
		if ((rdef == nullptr) || !rdef->IsAvailable(frame) || rdef->IsAbleToFly()) {
			return;
		}
		lastProd = frame;
		const float gap = std::max(0.f, need - l.respPow);
		const int k = std::max(1, std::min(3, (int)std::ceil(gap / std::max(rdef->GetPower(), 0.1f))));
		const AIFloat3& facPos = fac->GetPos(frame);
		for (int i = 0; i < k; ++i) {
			fm->Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::FIREPOWER, CRecruitTask::Priority::NOW, rdef, facPos, 64.f));
		}
		const std::string rname(rdef->GetDef()->GetName());
		c->LOG("[LEAK PROD] ai=%d id=%d t=%d:%02d n=%d unit=%s gap=%.0f distFactory=%.0f",
				c->GetSkirmishAIId(), l.id, frame / 1800, frame % 1800 / 30, k, rname.c_str(), gap, facPos.distance2D(l.lastPos));
	};
	if (enough()) {
		requestProd();
		return;
	}
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	std::vector<std::pair<float, CCircuitUnit*>> cand;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitUnit* u = kv.second;
		CCircuitDef* d = u->GetCircuitDef();
		if (!BarbIsArmy(d) || d->IsAbleToFly() || !d->HasSurfToLand() || d->IsRoleArty() || (d->GetSpeed() <= 0.f)) {
			continue;
		}
		const AIFloat3 p = u->GetPos(frame);
		const float dist = p.distance2D(l.lastPos);
		if (dist > 2500.f) {
			continue;
		}
		IUnitTask* t = u->GetTask();
		bool ok = (t->GetType() == IUnitTask::Type::IDLE);
		if (t->GetType() == IUnitTask::Type::FIGHTER) {
			const IFighterTask::FightType ft = static_cast<IFighterTask*>(t)->GetFightType();
			ok = (ft == IFighterTask::FightType::DEFEND)
				|| ((ft == IFighterTask::FightType::RAID) && (p.SqDistance2D(base) < SQUARE(BARB_LEAK_RING)));
		}
		if (ok) {
			cand.emplace_back(dist / d->GetSpeed(), u);
		}
	}
	std::sort(cand.begin(), cand.end(), [](const std::pair<float, CCircuitUnit*>& a, const std::pair<float, CCircuitUnit*>& b) {
		return a.first < b.first;
	});
	int sent = 0;
	float eta = 0.f;
	for (auto& cu : cand) {
		if (enough()) {
			break;
		}
		CCircuitUnit* u = cu.second;
		u->GetTask()->GetManager()->AssignPlayerTask(u);
		TRY_UNIT(c, u,
			u->CmdFightTo(l.lastPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
			u->CmdWantedSpeed(NO_SPEED_LIMIT);
		)
		const float pw = u->GetCircuitDef()->GetPower();
		l.respIds.push_back(u->GetId());
		l.respPow += pw;
		usedPow += pw;
		++l.respSent;
		++sent;
		eta = std::max(eta, cu.first);
	}
	if (sent > 0) {
		l.lastOrder = frame;
		c->LOG("[LEAK RESP] ai=%d id=%d t=%d:%02d sent=%d total=%d power=%.0f need=%.0f cap=%.0f eta=%.0f candidates=%d",
				c->GetSkirmishAIId(), l.id, frame / 1800, frame % 1800 / 30, sent, l.respSent, l.respPow, need, cap, eta,
				(int)cand.size());
	}
	requestProd();  // batch14 [LEAK PROD]
}

// [LEAK PORC] batch14: a real leak that cost us 100+ metal where no armed building of ours stands within 500
// of the first hit: one default cheap turret there, high priority (45 s per AI) - the same gap meets a gun next time.
static void BarbLeakPorc(CCircuitAI* c, const SBarbLeak& l, int frame, int& lastPorc)
{
	if ((l.ownNear > 0.f) || (l.lostV < 100.f) || (frame - lastPorc < FRAMES_PER_SEC * 45) || BarbOffAI(c, "BARB_NO_LEAK_PORC")) {
		return;
	}
	CCircuitDef* pdef = c->GetMilitaryManager()->GetDefaultPorc();
	if ((pdef == nullptr) || !pdef->IsAvailable(frame)) {
		return;
	}
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if (!d->IsMobile() && d->IsAttacker() && (kv.second->GetPos(frame).SqDistance2D(l.pos) < SQUARE(500.f))) {
			return;
		}
	}
	lastPorc = frame;
	c->GetBuilderManager()->Enqueue(TaskB::Common(IBuilderTask::BuildType::DEFENCE, IBuilderTask::Priority::HIGH,
			pdef, l.pos, SQUARE_SIZE * 2, true));
	const std::string pname(pdef->GetDef()->GetName());
	c->LOG("[LEAK PORC] ai=%d id=%d t=%d:%02d turret=%s x=%.0f z=%.0f lostValue=%.0f",
			c->GetSkirmishAIId(), l.id, frame / 1800, frame % 1800 / 30, pname.c_str(), l.pos.x, l.pos.z, l.lostV);
}

static void BarbLeakRelease(CCircuitAI* c, SBarbLeak& l)  // [LEAK RESP] back to normal control
{
	for (int id : l.respIds) {
		CCircuitUnit* u = c->GetTeamUnit(id);
		if ((u != nullptr) && (u->GetTask()->GetType() == IUnitTask::Type::PLAYER)) {
			ITaskModule* mgr = u->GetTask()->GetManager();
			mgr->AssignTask(u, mgr->GetIdleTask());
		}
	}
	l.respIds.clear();
}

// ---- batch15 [PROJECT] T1 air strike
bool BarbProjectPause(CCircuitAI* c)  // FactoryManager.cpp: ground factories wait while a project saves and builds
{
	auto it = barbProject.find(c->GetSkirmishAIId());
	return (it != barbProject.end()) && (it->second.phase >= 1) && (it->second.phase <= 3) && !it->second.hold;  // batch15d
}

static bool BarbIsAirPlant(CCircuitAI* c, CCircuitDef* d)  // static builder that can make a bomber
{
	static std::map<std::pair<int, int>, bool> cache;
	const std::pair<int, int> key(c->GetSkirmishAIId(), d->GetId());
	auto it = cache.find(key);
	if (it != cache.end()) {
		return it->second;
	}
	bool res = false;
	if (!d->IsMobile() && d->IsBuilder()) {
		for (CCircuitDef& o : c->GetCircuitDefs()) {
			if (o.IsAbleToFly() && o.IsRoleBomber() && d->CanBuild(&o)) {
				res = true;
				break;
			}
		}
	}
	cache[key] = res;
	return res;
}

static bool BarbPickAirPlant(CCircuitAI* c, int frame, CCircuitDef*& plant, CCircuitDef*& bomber)
{
	plant = bomber = nullptr;
	std::set<CCircuitDef*> builders;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if (d->IsMobile() && d->IsBuilder()) {
			builders.insert(d);
		}
	}
	float best = 1e9f;
	for (CCircuitDef& d : c->GetCircuitDefs()) {
		if (d.IsMobile() || !d.IsAvailable(frame) || (d.GetCostM() >= best) || !BarbIsAirPlant(c, &d)) {
			continue;
		}
		bool canBuild = false;
		for (CCircuitDef* b : builders) {
			if (b->CanBuild(&d)) {
				canBuild = true;
				break;
			}
		}
		if (!canBuild) {
			continue;
		}
		CCircuitDef* bb = nullptr;
		for (CCircuitDef& o : c->GetCircuitDefs()) {
			if (o.IsAbleToFly() && o.IsRoleBomber() && d.CanBuild(&o) && o.IsAvailable(frame)
				&& ((bb == nullptr) || (o.GetCostM() < bb->GetCostM())))
			{
				bb = &o;
			}
		}
		if (bb != nullptr) {
			best = d.GetCostM();
			plant = &d;
			bomber = bb;
		}
	}
	return plant != nullptr;
}

static int BarbKnownAA(CCircuitAI* c, int allyTeam)
{
	int n = 0;
	for (auto& kv : c->GetEnemyInfos()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if ((d != nullptr) && (kv.second->GetAllyTeam() == allyTeam) && !d->IsAbleToFly() && d->IsAttacker() && d->HasSurfToAir()) {
			++n;
		}
	}
	return n;
}

static void BarbProjectTick(CCircuitAI* c, SBarbMeasure& m, int frame)
{
	if (BarbOffAI(c, "BARB_NO_PROJECT") || (getenv("BARB_AIRSTRIKE") == nullptr)) {  // batch15f air strike off unless BARB_AIRSTRIKE is set
		return;
	}
	const int ai = c->GetSkirmishAIId();
	SBarbProject& p = barbProject[ai];
	if (!p.vets.empty() && (frame >= p.nextTally)) {  // batch15d [PROJECT TALLY] lifetime score of project bombers
		p.nextTally = frame + FRAMES_PER_SEC * 120;
		int alive = 0;
		for (int id : p.vets) {
			alive += (c->GetTeamUnit(id) != nullptr) ? 1 : 0;
		}
		c->LOG("[PROJECT TALLY] ai=%d t=%d:%02d bombers=%d alive=%d killed=%d/%.0f lost=%d/%.0f", ai, frame / 1800,
				frame % 1800 / 30, (int)p.vets.size(), alive, p.vetKillN, p.vetKillV, p.vetLostN, p.vetLostV);
	}
	const int min = frame / (FRAMES_PER_SEC * 60);
	const int sec = (frame - p.phaseStart) / FRAMES_PER_SEC;
	CEconomyManager* em = c->GetEconomyManager();
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	bool leak = false;
	for (const SBarbLeak& l : m.leaks) {
		leak |= (l.ownNear <= 0.f) && (frame - l.lastHit < FRAMES_PER_SEC * 10);
	}
	auto setPhase = [&](int ph) {
		p.phase = ph;
		p.phaseStart = frame;
	};
	auto finish = [&](const char* how, const char* reason) {
		const bool ok = (p.phase == 4) && (p.killV >= p.lostV) && (p.killN > 0);
		if (p.phase == 4) {
			p.bar = ok ? std::max(0.5f, p.bar - 0.05f) : std::min(0.8f, p.bar + 0.1f);
		}
		c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d %s phase=%d reason=%s dur=%d bombers=%d lost=%d/%.0f killed=%d/%.0f score=%s bar=%.2f",
				ai, p.id, frame / 1800, frame % 1800 / 30, how, p.phase, reason, (frame - p.start) / FRAMES_PER_SEC,
				(int)p.bombers.size(), p.lostN, p.lostV, p.killN, p.killV, (p.phase == 4) ? (ok ? "ok" : "fail") : "-", p.bar);
		p.phase = 0;
		p.hold = false;  // batch15d
		p.cooldownUntil = frame + FRAMES_PER_SEC * 300;
		p.bombers.clear();
		p.preBombers.clear();
	};
	if ((p.phase >= 1) && (p.phase <= 3)) {  // guards while factories are paused
		const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
		const bool threat = hs.rebuild || ((hs.threat > 150.f) && (hs.army < hs.threat));
		if (p.phase == 1) {  // saving: a threat to the base or low confidence cancels (batch15e: a leak only holds)
			const char* why = threat ? "threat" : ((m.lastConf >= 0.f) && (m.lastConf < 0.3f)) ? "confidence" : nullptr;
			if (why != nullptr) {
				finish("ABORT", why);
				return;
			}
		}
		const bool h = (p.phase == 1) ? leak : threat;  // batch15e
		if (h != p.hold) {  // factories run again while it lasts; the project carries on afterwards
			p.hold = h;
			c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d HOLD %s phase=%d", ai, p.id, frame / 1800, frame % 1800 / 30,
					h ? ((p.phase == 1) ? "on (leak, factories resume)" : "on (base under threat, factories resume)") : "off", p.phase);
		}
	}
	switch (p.phase) {
		case 0: {
			if ((frame < p.nextCheck) || (frame < p.cooldownUntil) || (min < 8) || (min >= 25)) {
				return;
			}
			p.nextCheck = frame + FRAMES_PER_SEC * 10;
			if ((m.lastConf < p.bar) || (m.prevConf < p.bar) || leak || (em->GetAvgMetalIncome() < 15.f)) {
				return;
			}
			const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
			if (hs.rebuild || ((hs.threat > 150.f) && (hs.army < hs.threat))) {
				return;
			}
			for (auto& kv : c->GetTeamUnits()) {
				if (BarbIsAirPlant(c, kv.second->GetCircuitDef())) {
					return;  // v1: only when we have no air plant yet
				}
			}
			COpponentHeatMap* hm = c->GetMapManager()->GetHeatMap();
			float fdist = -1.f;
			p.focus = (hm != nullptr) ? hm->GetFocusOpponent(base, &fdist) : -1;
			if (p.focus < 0) {
				return;
			}
			p.aaAtStart = BarbKnownAA(c, p.focus);
			if ((p.aaAtStart > 3) || !BarbPickAirPlant(c, frame, p.plantDef, p.bomberDef)) {
				return;
			}
			p.id++;
			p.start = frame;
			p.conf = m.lastConf;
			p.need = p.plantDef->GetCostM() + 6.f * p.bomberDef->GetCostM();
			p.target = std::min(p.plantDef->GetCostM() + 2.f * p.bomberDef->GetCostM(), 0.8f * em->GetMetalStore());  // batch15c plant + 2 bombers, the rest from income
			p.saveLimit = FRAMES_PER_SEC * (int)(60.f + 240.f * std::min(1.f, p.conf));
			p.killV = p.lostV = 0.f;
			p.killN = p.lostN = 0;
			p.plantId = -1;
			setPhase(1);
			const std::string pn(p.plantDef->GetDef()->GetName()), bn(p.bomberDef->GetDef()->GetName());
			c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d START type=airstrike plant=%s bomber=%s need=%.0f target=%.0f metal=%.0f conf=%.2f bar=%.2f focus=%d focusAA=%d income=%.1f saveLimit=%d",
					ai, p.id, frame / 1800, frame % 1800 / 30, pn.c_str(), bn.c_str(), p.need, p.target, em->GetMetalCur(),
					p.conf, p.bar, p.focus, p.aaAtStart, em->GetAvgMetalIncome(), p.saveLimit / FRAMES_PER_SEC);
			break;
		}
		case 1: {
			if (em->GetMetalCur() >= p.target) {
				CFactoryManager* fm = c->GetFactoryManager();
				CCircuitDef* repr = fm->GetRepresenter(p.plantDef);
				c->GetBuilderManager()->Enqueue(TaskB::Factory(IBuilderTask::Priority::NOW, p.plantDef, base,  // batch15b NOW
						(repr != nullptr) ? repr : p.bomberDef));
				c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d BUILD saved=%.0f in %d s", ai, p.id, frame / 1800, frame % 1800 / 30,
						em->GetMetalCur(), sec);
				setPhase(2);
			} else if (frame - p.phaseStart > p.saveLimit) {
				finish("ABORT", "save-timeout");
			}
			break;
		}
		case 2: {
			for (auto& kv : c->GetTeamUnits()) {
				CCircuitUnit* u = kv.second;
				if ((u->GetCircuitDef() == p.plantDef) && u->IsFinished()) {
					p.plantId = u->GetId();
					p.preBombers.clear();
					for (auto& kv2 : c->GetTeamUnits()) {
						if (kv2.second->GetCircuitDef()->IsRoleBomber()) {
							p.preBombers.insert(kv2.first);
						}
					}
					const AIFloat3& pos = u->GetPos(frame);
					for (int i = 0; i < 6; ++i) {
						c->GetFactoryManager()->Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::FIREPOWER,
								CRecruitTask::Priority::NOW, p.bomberDef, pos, 64.f));
					}
					c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d BOMBERS plant up after %d s, 6 ordered", ai, p.id, frame / 1800,
							frame % 1800 / 30, sec);
					setPhase(3);
					return;
				}
			}
			if (frame - p.phaseStart > FRAMES_PER_SEC * 300) {  // batch15b 180 -> 300 s
				int frames = 0;
				for (auto& kv : c->GetTeamUnits()) {
					frames += (kv.second->GetCircuitDef() == p.plantDef) ? 1 : 0;
				}
				finish("ABORT", (frames > 0) ? "build-timeout-started" : "build-timeout-never-started");
			}
			break;
		}
		case 3: {
			for (auto& kv : c->GetTeamUnits()) {
				CCircuitUnit* u = kv.second;
				if (u->GetCircuitDef()->IsRoleBomber() && u->IsFinished() && (p.preBombers.count(kv.first) == 0)) {
					p.bombers.insert(kv.first);
					p.vets.insert(kv.first);  // batch15d
				}
			}
			const int n = (int)p.bombers.size();
			if ((n >= 6) || ((sec > 150) && (n >= 2))) {
				p.aaAtStart = BarbKnownAA(c, p.focus);
				c->LOG("[PROJECT] ai=%d id=%d t=%d:%02d STRIKE bombers=%d after %d s, focusAA=%d", ai, p.id, frame / 1800,
						frame % 1800 / 30, n, sec, p.aaAtStart);
				setPhase(4);
			} else if (sec > 240) {
				finish("END", "no-bombers");
			}
			break;
		}
		case 4: {
			const int n = (int)p.bombers.size();
			if (sec > 180) {
				finish("END", "time");
			} else if ((n > 0) && (p.lostN * 2 >= n)) {
				finish("END", "half-lost");
			} else if ((sec > 60) && (p.lostN >= 2) && (p.lostV > p.killV)) {
				finish("END", "losing");
			} else if ((frame % (FRAMES_PER_SEC * 10) < FRAMES_PER_SEC) && (BarbKnownAA(c, p.focus) >= p.aaAtStart + 2)) {
				finish("END", "new-aa");
			}
			break;
		}
		default:
			break;
	}
}

// ---- batch16k [SCREEN] fighters/scouts fly ahead of a bomber strike to soak the AA
void BarbScreenRequest(CCircuitAI* c, const AIFloat3& from, const AIFloat3& to, int bombers)  // BombTask.cpp
{
	if (BarbOffAI(c, "BARB_NO_SCREEN") || !c->GetEnemyManager()->IsAirEndgame()) {
		return;
	}
	const int ai = c->GetSkirmishAIId();
	const int frame = c->GetLastFrame();
	SBarbScreen& s = barbScreen[ai];
	if (s.until > frame) {
		if (s.to.SqDistance2D(to) < SQUARE(2500.f)) {  // batch16l same strike: follow the bombers' latest aim
			s.to = to;
			s.until = frame + FRAMES_PER_SEC * 20;
		}
		return;  // one screen at a time
	}
	if (frame - s.lastStart < FRAMES_PER_SEC * 10) {
		return;
	}
	s.lastStart = frame;
	const AIFloat3& home = c->GetSetupManager()->GetBasePos();  // batch16l
	const int need = std::max(4, std::min(16, bombers * 2));
	std::vector<std::pair<float, CCircuitUnit*>> cand;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitUnit* u = kv.second;
		CCircuitDef* d = u->GetCircuitDef();
		if (!d->IsAbleToFly() || !(d->IsRoleAA() || d->IsRoleScout()) || d->IsBuilder() || u->GetUnit()->IsBeingBuilt()) {
			continue;
		}
		IUnitTask* t = u->GetTask();
		if ((t == nullptr) || (t->GetType() == IUnitTask::Type::RETREAT) || (t->GetType() == IUnitTask::Type::PLAYER)
			|| (u->GetHealthPercent() < 0.6f))
		{
			continue;
		}
		const AIFloat3 up = u->GetPos(frame);
		const float sq = up.SqDistance2D(from);
		if ((sq < SQUARE(2500.f)) || (up.SqDistance2D(home) < SQUARE(2500.f))) {  // batch16l: near the group or at home
			cand.push_back(std::make_pair(sq, u));
		}
	}
	if (cand.size() < 2) {
		c->LOG("[SCREEN] ai=%d t=%d:%02d NONE bombers=%d (no fighters/scouts near the group or home)", ai, frame / 1800, frame % 1800 / 30, bombers);
		return;
	}
	std::sort(cand.begin(), cand.end(), [](const std::pair<float, CCircuitUnit*>& a, const std::pair<float, CCircuitUnit*>& b) {
		return a.first < b.first;
	});
	int nAA = 0, nScout = 0;
	s.ids.clear();
	for (auto& cu : cand) {
		if ((int)s.ids.size() >= need) {
			break;
		}
		CCircuitUnit* u = cu.second;
		u->GetTask()->GetManager()->AssignPlayerTask(u);
		TRY_UNIT(c, u,
			u->CmdFightTo(to, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
			u->CmdWantedSpeed(NO_SPEED_LIMIT);
		)
		s.ids.push_back(u->GetId());
		if (u->GetCircuitDef()->IsRoleAA()) {
			++nAA;
		} else {
			++nScout;
		}
	}
	s.to = to;
	s.from = from;
	s.until = frame + FRAMES_PER_SEC * 20;
	s.lastOrder = frame;
	s.bombers = bombers;
	s.sentNow = (int)s.ids.size();
	s.lostN = 0;
	s.lostV = 0.f;
	c->LOG("[SCREEN] ai=%d t=%d:%02d START bombers=%d screen=%d (fighters %d, scouts %d) dist=%.0f candidates=%d", ai, frame / 1800,
			frame % 1800 / 30, bombers, s.sentNow, nAA, nScout, from.distance2D(to), (int)cand.size());
}

void BarbScreenDepart(CCircuitAI* c, const AIFloat3& from, const AIFloat3& to, int bombers)  // BombTask.cpp batch16l
{
	if (to.SqDistance2D(c->GetSetupManager()->GetBasePos()) > SQUARE(3000.f)) {  // heading out, not roaming at home
		BarbScreenRequest(c, from, to, bombers);
	}
}

// ---- batch16l [TARGET CMP] log only: what the bombers engage vs the best-value target the same group could take on
static std::map<int, int> barbCmpNext;
void BarbTargetCompare(CCircuitAI* c, CCircuitUnit* leader, CEnemyInfo* target, float maxPower, int bombers)  // BombTask.cpp
{
	const int ai = c->GetSkirmishAIId();
	const int frame = c->GetLastFrame();
	int& next = barbCmpNext[ai];
	if ((frame < next) || (leader == nullptr) || (target == nullptr) || BarbOffAI(c, "BARB_NO_TARGET_CMP")) {
		return;
	}
	next = frame + FRAMES_PER_SEC * 20;
	struct SCell {
		float v = 0.f, top = -1.f;
		AIFloat3 pos;
		std::string name;
	};
	const float R = 250.f;
	const AIFloat3 tPos = target->GetPos();
	float actualV = 0.f;
	std::map<std::pair<int, int>, SCell> cells;
	for (auto& kv : c->GetEnemyInfos()) {
		CEnemyInfo* e = kv.second;
		CCircuitDef* d = e->GetCircuitDef();
		if (e->IsHidden() || (d == nullptr) || d->IsAbleToFly()) {
			continue;
		}
		const AIFloat3 p = e->GetPos();
		const float cost = d->GetCostM();
		if (p.SqDistance2D(tPos) < SQUARE(R)) {
			actualV += cost;
		}
		SCell& cl = cells[std::make_pair((int)(p.x / R), (int)(p.z / R))];
		cl.v += cost;
		if (cost > cl.top) {
			cl.top = cost;
			cl.pos = p;
			cl.name = d->GetDef()->GetName();
		}
	}
	CThreatMap* tm = c->GetThreatMap();
	const AIFloat3 lPos = leader->GetPos(frame);
	const float tDist = lPos.distance2D(tPos);
	const SCell* best = nullptr;
	const SCell* nearC = nullptr;
	float bestThr = 0.f, nearThr = 0.f;
	int eligible = 0;
	for (auto& kv : cells) {
		const SCell& cl = kv.second;
		const float thr = tm->GetThreatAt(leader, cl.pos);
		if (thr >= maxPower) {
			continue;
		}
		++eligible;
		if ((best == nullptr) || (cl.v > best->v)) {
			best = &cl;
			bestThr = thr;
		}
		if ((lPos.SqDistance2D(cl.pos) < SQUARE(tDist + 1500.f)) && ((nearC == nullptr) || (cl.v > nearC->v))) {
			nearC = &cl;
			nearThr = thr;
		}
	}
	const std::string an = (target->GetCircuitDef() != nullptr) ? std::string(target->GetCircuitDef()->GetDef()->GetName()) : std::string("unknown");
	const float ac = (target->GetCircuitDef() != nullptr) ? target->GetCircuitDef()->GetCostM() : 0.f;
	c->LOG("[TARGET CMP] ai=%d t=%d:%02d bombers=%d power=%.0f actual=%s cost=%.0f value=%.0f threat=%.0f dist=%.0f"
			" | best=%s value=%.0f threat=%.0f dist=%.0f | bestNear=%s value=%.0f threat=%.0f dist=%.0f | cells=%d eligible=%d",
			ai, frame / 1800, frame % 1800 / 30, bombers, maxPower, an.c_str(), ac, actualV, tm->GetThreatAt(leader, tPos), tDist,
			(best != nullptr) ? best->name.c_str() : "none", (best != nullptr) ? best->v : 0.f, bestThr,
			(best != nullptr) ? lPos.distance2D(best->pos) : -1.f,
			(nearC != nullptr) ? nearC->name.c_str() : "none", (nearC != nullptr) ? nearC->v : 0.f, nearThr,
			(nearC != nullptr) ? lPos.distance2D(nearC->pos) : -1.f, (int)cells.size(), eligible);
}

// ---- batch16o [OBJECTIVE] bombers go for economy/production/commanders; [DISRUPT] what dies near our strikes
static float BarbObjClass(CCircuitAI* c, CCircuitDef* d, int* cls)  // weight; cls 1 conv 2 fusion 3 energy 4 nano 5 mex 6 factory 7 com
{
	*cls = 0;
	if ((d == nullptr) || d->IsAbleToFly()) {
		return 0.f;
	}
	const std::string n(d->GetDef()->GetName());
	auto has = [&n](const char* s) { return n.find(s) != std::string::npos; };
	if ((n == "armcom") || (n == "corcom") || (n == "legcom")) { *cls = 7; return 2.f; }
	if (d->IsMobile()) {
		return 0.f;
	}
	if (has("fus")) { *cls = 2; return 3.f; }
	if (has("makr") || has("mmkr")) { *cls = 1; return 2.f; }
	if (has("nanotc")) { *cls = 4; return 2.f; }
	if ((n == "armwin") || (n == "corwin") || has("wint2") || has("solar") || has("advsol") || has("geo") || has("tide")) { *cls = 3; return 1.f; }
	if (has("mex") || has("moho")) { *cls = 5; return 1.f; }
	if (c->GetFactoryManager()->GetFactoryDef(d) != nullptr) { *cls = 6; return 1.5f; }
	return 0.f;
}
struct SBarbObjCell {
	float v = 0.f, top = -1.f;
	AIFloat3 pos;
	int id = -1, cls = 0;
};
struct SBarbObj {
	int next = 0, nextLog = 0;
	std::vector<SBarbObjCell> top;  // best cells, value descending
	std::deque<std::pair<int, AIFloat3>> strikes;  // [DISRUPT] recent engage spots
	std::array<float, 8> n{}, v{};  // [DISRUPT] by class
	int nextDisruptLog = FRAMES_PER_SEC * 120;
	std::map<int, int> lastHit;  // batch16p bomber id -> frame of its last hit
	std::map<CCircuitDef*, std::array<float, 2>> dmg;  // batch16p bomber type -> {passes, damage}
};
static std::map<int, SBarbObj> barbObj;
// batch16p: damage one bomber deals per pass, learned from our own strikes (prior 600 weighs as 2 passes)
#define BARB_BOMB_PRIOR 600.f
static float BarbBombEst(SBarbObj& o, CCircuitDef* d)
{
	auto it = o.dmg.find(d);
	const float n = (it != o.dmg.end()) ? it->second[0] : 0.f;
	const float v = (it != o.dmg.end()) ? it->second[1] : 0.f;
	return (v + BARB_BOMB_PRIOR * 2.f) / (n + 2.f);
}
static void BarbBombDamage(CCircuitAI* c, int attackerId, float damage)  // EnemyDamaged
{
	SBarbMeasure& m = barbMeasure[c->GetSkirmishAIId()];
	if ((damage <= 0.f) || (m.airIds.count(attackerId) == 0)) {
		return;
	}
	CCircuitUnit* u = c->GetTeamUnit(attackerId);
	if ((u == nullptr) || !u->GetCircuitDef()->IsRoleBomber()) {
		return;
	}
	SBarbObj& o = barbObj[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	int& last = o.lastHit[attackerId];
	std::array<float, 2>& s = o.dmg[u->GetCircuitDef()];
	if (frame - last > FRAMES_PER_SEC * 3) {
		s[0] += 1.f;  // a new pass
	}
	last = frame;
	s[1] += damage;
}
// ---- batch16q [STRIKE RESULT] one targeting mode per bomber group, results per sortie
struct SBarbStrike {
	int mode = -1;
	int open = -1;  // frame the open sortie first engaged, -1 = none
	AIFloat3 pos;
	std::string tgt, cls;
	float hp = 0.f, eco = 0.f, ecoN = 0.f, all = 0.f;
	int size = 0;
	std::vector<std::pair<int, float>> ids;  // bombers at engage and their cost
	const void* escTask = nullptr;  // batch17b [ESCORT] the wave we follow
	int escPlan = 0, escId = -1, escN = 0;
	AIFloat3 escPos;
	int escNoWave = 0, escNoObj = 0, escGone = 0, escFar = 0;  // batch17c [ESCORT DIAG] why a package is not ready
	float escMinD = -1.f;
	int escT0 = -1;  // batch17d: frame the package became ready
	float escD = -1.f;  // batch17d: last leader-to-objective distance
	int aaN = 0, aaF = 0;  // batch17e [STRIKE AA] ground AA / fighters near the target at engage
	float aaM = 0.f, aaT = 0.f, fM = 0.f, bombM = 0.f;
};
static std::map<std::pair<int, const void*>, SBarbStrike> barbStrike;
static std::map<int, int> barbStrikeNext;
static int BarbStrikeMode(CCircuitAI* c, const void* task)
{
	SBarbStrike& s = barbStrike[std::make_pair(c->GetSkirmishAIId(), task)];
	if (s.mode < 0) {
		s.mode = BarbOffAI(c, "BARB_NO_OBJECTIVE") ? 0
				: ((getenv("BARB_ESCORT_TEST") != nullptr) ? (((barbStrikeNext[c->GetSkirmishAIId()]++ % 2) == 0) ? 3 : 1)  // batch17b
				: ((getenv("BARB_STRIKE_ROTATE") != nullptr) ? (barbStrikeNext[c->GetSkirmishAIId()]++ % 3) : 1));  // batch16r: mode 1 for all
	}
	return s.mode;
}

static CEnemyInfo* BarbObjEval(CCircuitAI* c, CCircuitUnit* leader, const std::set<CCircuitUnit*>& units, float maxPower,
		int* needOut, bool doLog, float riskMulIn)  // batch16p/q
{
	if ((leader == nullptr) || BarbOffAI(c, "BARB_NO_OBJECTIVE") || !c->GetEnemyManager()->IsAirEndgame()
		|| !leader->GetCircuitDef()->HasSurfToLand())  // torpedo bombers keep BARb's choice
	{
		return nullptr;
	}
	const int ai = c->GetSkirmishAIId();
	const int frame = c->GetLastFrame();
	SBarbObj& o = barbObj[ai];
	if (frame >= o.next) {  // rebuild the objective map
		o.next = frame + FRAMES_PER_SEC * 5;
		const float R = 300.f;
		std::map<std::pair<int, int>, SBarbObjCell> cells;
		for (auto& kv : c->GetEnemyInfos()) {
			CEnemyInfo* e = kv.second;
			if (e->IsHidden()) {
				continue;
			}
			int cls;
			const float w = BarbObjClass(c, e->GetCircuitDef(), &cls);
			if (w <= 0.f) {
				continue;
			}
			if ((cls != 1) && (cls != 3) && (getenv("BARB_OBJ_ALL") == nullptr)) {
				continue;  // batch16r: only energy/converter clusters are worth the trip
			}
			const AIFloat3 p = e->GetPos();
			if (p.y < -SQUARE_SIZE * 5) {
				continue;  // under water
			}
			const float val = e->GetCircuitDef()->GetCostM() * w;
			SBarbObjCell& cl = cells[std::make_pair((int)(p.x / R), (int)(p.z / R))];
			cl.v += val;
			if (val > cl.top) {
				cl.top = val;
				cl.pos = p;
				cl.id = e->GetId();
				cl.cls = cls;
			}
		}
		o.top.clear();
		for (auto& kv : cells) {
			o.top.push_back(kv.second);
		}
		std::sort(o.top.begin(), o.top.end(), [](const SBarbObjCell& a, const SBarbObjCell& b) { return a.v > b.v; });
		if (o.top.size() > 24) {
			o.top.resize(24);
		}
	}
	const float riskMul = riskMulIn;  // batch16q: set by the group's mode
	CThreatMap* tm = c->GetThreatMap();
	const AIFloat3 lPos = leader->GetPos(frame);
	float groupDmg = 0.f;  // batch16p: what one pass of this group should deal
	for (CCircuitUnit* u : units) {
		groupDmg += BarbBombEst(o, u->GetCircuitDef());
	}
	const float perBomber = units.empty() ? BARB_BOMB_PRIOR : (groupDmg / units.size());
	const SBarbObjCell* best = nullptr;  // best objective this group can destroy in one pass
	CEnemyInfo* bestE = nullptr;
	float bestScore = 0.f, bestThr = 0.f, bestHp = 0.f;
	const SBarbObjCell* any = nullptr;  // best objective regardless of size
	CEnemyInfo* anyE = nullptr;
	float anyScore = 0.f, anyHp = 0.f;
	for (const SBarbObjCell& cl : o.top) {
		CEnemyInfo* e = c->GetEnemyInfo(cl.id);
		if ((e == nullptr) || e->IsHidden() || (e->GetCircuitDef() == nullptr)
			|| ((e->GetCircuitDef()->GetCategory() & leader->GetCircuitDef()->GetTargetCategory()) == 0))
		{
			continue;
		}
		const float thr = tm->GetThreatAt(leader, e->GetPos());
		if (thr >= maxPower * riskMul) {
			continue;
		}
		const float hp = (e->GetHealth() > 0.f) ? e->GetHealth() : e->GetCircuitDef()->GetHealth();
		const float score = cl.v / (1.f + lPos.distance2D(e->GetPos()) / 6000.f);
		if (score > anyScore) {
			anyScore = score;
			any = &cl;
			anyE = e;
			anyHp = hp;
		}
		if ((groupDmg >= 1.2f * hp) && (score > bestScore)) {
			bestScore = score;
			best = &cl;
			bestE = e;
			bestThr = thr;
			bestHp = hp;
		}
	}
	if (needOut != nullptr) {
		*needOut = (anyE != nullptr) ? (int)std::ceil(1.2f * anyHp / std::max(perBomber, 1.f)) : 0;
	}
	if (doLog && (anyE != nullptr) && (frame >= o.nextLog)) {
		o.nextLog = frame + FRAMES_PER_SEC * 10;
		static const char* cn[] = {"-", "converter", "fusion", "energy", "nano", "mex", "factory", "commander"};
		const std::string an(anyE->GetCircuitDef()->GetDef()->GetName());
		const std::string bn = (bestE != nullptr) ? std::string(bestE->GetCircuitDef()->GetDef()->GetName()) : std::string("none");
		c->LOG("[OBJECTIVE] ai=%d t=%d:%02d PICK %s (%s) hp=%.0f threat=%.0f limit=%.0f | top %s (%s) hp=%.0f | group=%d dmg=%.0f",
				ai, frame / 1800, frame % 1800 / 30, bn.c_str(), (best != nullptr) ? cn[best->cls] : "-", bestHp, bestThr,
				maxPower * riskMul, an.c_str(), cn[any->cls], anyHp, (int)units.size(), groupDmg);
	}
	return bestE;
}

// batch17b [ESCORT] is the wave we follow at our objective yet? (re)plans every 5 s
static float BarbEscEnv(const char* k, float def)  // batch17c
{
	const char* v = getenv(k);
	return (v != nullptr) ? (float)atof(v) : def;
}

static bool BarbEscortReady(CCircuitAI* c, const void* task, CCircuitUnit* leader, const std::set<CCircuitUnit*>& units)
{
	const int ai = c->GetSkirmishAIId();
	SBarbStrike& s = barbStrike[std::make_pair(ai, task)];
	const int frame = c->GetLastFrame();
	s.escD = -1.f;  // batch17d
	const std::set<IFighterTask*>& tasks = c->GetMilitaryManager()->GetTasks(IFighterTask::FightType::ATTACK);
	ISquadTask* wave = nullptr;
	for (IFighterTask* t : tasks) {
		if ((const void*)t == s.escTask) {
			wave = static_cast<ISquadTask*>(t);
		}
	}
	const bool sticky = (BarbEscEnv("BARB_ESCORT_STICKY", 1.f) != 0.f);  // batch17d: keep a live objective
	if ((frame >= s.escPlan) && ((wave == nullptr) || (s.escId < 0) || (c->GetEnemyInfo(s.escId) == nullptr) || !sticky)) {
		s.escPlan = frame + FRAMES_PER_SEC * 5;
		const AIFloat3& home = c->GetSetupManager()->GetBasePos();
		const int minWave = (getenv("BARB_ESCORT_MIN") != nullptr) ? std::max(1, atoi(getenv("BARB_ESCORT_MIN"))) : 4;  // batch17d: was 8
		ISquadTask* best = nullptr;
		AIFloat3 bestT;
		size_t bestN = 0;
		for (IFighterTask* t : tasks) {
			ISquadTask* sq = static_cast<ISquadTask*>(t);
			if (sq->GetLeader() == nullptr) {
				continue;
			}
			const AIFloat3 tgt = (sq->GetTarget() != nullptr) ? sq->GetTarget()->GetPos() : sq->GetPosition();
			const size_t n = sq->GetAssignees().size();
			if ((tgt.x < 0.f) || (tgt.SqDistance2D(home) < SQUARE(3000.f)) || ((int)n < minWave) || (n <= bestN)) {
				continue;
			}
			best = sq;
			bestT = tgt;
			bestN = n;
		}
		s.escTask = best;
		s.escId = -1;
		s.escN = (int)bestN;
		if (best == nullptr) {
			s.escNoWave++;  // batch17c
			return false;
		}
		wave = best;
		SBarbObj& o = barbObj[ai];
		float groupDmg = 0.f;
		for (CCircuitUnit* u : units) {
			groupDmg += BarbBombEst(o, u->GetCircuitDef());
		}
		std::map<std::pair<int, int>, std::pair<float, CEnemyInfo*>> cells;
		for (auto& kv : c->GetEnemyInfos()) {
			CEnemyInfo* e = kv.second;
			CCircuitDef* d = e->GetCircuitDef();
			if (e->IsHidden() || (d == nullptr) || (e->GetPos().SqDistance2D(bestT) > SQUARE(BarbEscEnv("BARB_ESCORT_OBJR", 3000.f)))) {  // batch17c/d
				continue;
			}
			int cls;
			BarbObjClass(c, d, &cls);
			if ((cls != 1) && (cls != 3)) {
				continue;
			}
			const AIFloat3& p = e->GetPos();
			auto& cl = cells[std::make_pair((int)(p.x / 300.f), (int)(p.z / 300.f))];
			cl.first += d->GetCostM();
			const float hp = (e->GetHealth() > 0.f) ? e->GetHealth() : d->GetHealth();
			if ((groupDmg >= 1.2f * hp) && ((cl.second == nullptr) || (d->GetCostM() > cl.second->GetCircuitDef()->GetCostM()))) {
				cl.second = e;
			}
		}
		float bestV = 0.f;
		for (auto& kv : cells) {
			if ((kv.second.second != nullptr) && (kv.second.first > bestV)) {
				bestV = kv.second.first;
				s.escId = kv.second.second->GetId();
				s.escPos = kv.second.second->GetPos();
			}
		}
	}
	if ((wave == nullptr) || (s.escId < 0)) {
		if (wave == nullptr) {  // batch17d: count a vanished wave as noWave
			s.escNoWave++;
		} else {
			s.escNoObj++;  // batch17c
		}
		return false;
	}
	if (c->GetEnemyInfo(s.escId) == nullptr) {
		s.escGone++;  // batch17c
		s.escPlan = 0;  // objective gone: plan again
		return false;
	}
	CCircuitUnit* wl = wave->GetLeader();
	if (wl == nullptr) {  // batch17c
		s.escNoWave++;
		return false;
	}
	const float dWl = std::sqrt(wl->GetPos(frame).SqDistance2D(s.escPos));
	if ((s.escMinD < 0.f) || (dWl < s.escMinD)) {
		s.escMinD = dWl;
	}
	s.escD = dWl;  // batch17d
	if (dWl >= BarbEscEnv("BARB_ESCORT_R", 1600.f)) {
		s.escFar++;
		return false;
	}
	return true;
}

CEnemyInfo* BarbObjectiveTarget(CCircuitAI* c, const void* task, CCircuitUnit* leader, const std::set<CCircuitUnit*>& units, float maxPower)  // BombTask.cpp
{
	if (!c->GetEnemyManager()->IsAirEndgame()) {
		return nullptr;
	}
	const int mode = BarbStrikeMode(c, task);  // batch16q: 0 BARb's choice, 1 objective at 1.0x AA limit, 2 at 1.5x
	if (mode == 0) {
		return nullptr;
	}
	if (mode == 3) {  // batch17b [ESCORT] the objective our wave is heading for
		const SBarbStrike& s = barbStrike[std::make_pair(c->GetSkirmishAIId(), task)];
		CEnemyInfo* e = (s.escId >= 0) ? c->GetEnemyInfo(s.escId) : nullptr;
		if ((e != nullptr) && !e->IsHidden()) {
			return e;
		}
	}
	return BarbObjEval(c, leader, units, maxPower, nullptr, true, (mode == 2) ? 1.5f : 1.f);  // batch17b: modes 1/3/4 at 1.0x
}

void BarbStrikeEngage(CCircuitAI* c, const void* task, CEnemyInfo* t, const std::set<CCircuitUnit*>& units)  // BombTask.cpp
{
	if ((t == nullptr) || !c->GetEnemyManager()->IsAirEndgame()) {
		return;
	}
	BarbStrikeMode(c, task);
	SBarbStrike& s = barbStrike[std::make_pair(c->GetSkirmishAIId(), task)];
	if (s.open >= 0) {
		return;  // one sortie at a time per group
	}
	static const char* cn[] = {"other", "converter", "fusion", "energy", "nano", "mex", "factory", "commander"};
	CCircuitDef* d = t->GetCircuitDef();
	int cls;
	BarbObjClass(c, d, &cls);
	s.open = c->GetLastFrame();
	s.pos = t->GetPos();
	s.tgt = (d != nullptr) ? std::string(d->GetDef()->GetName()) : std::string("unknown");
	s.cls = cn[(d != nullptr) ? cls : 0];
	s.hp = (t->GetHealth() > 0.f) ? t->GetHealth() : ((d != nullptr) ? d->GetHealth() : 0.f);
	s.eco = s.ecoN = s.all = 0.f;
	s.size = (int)units.size();
	s.ids.clear();
	for (CCircuitUnit* u : units) {
		s.ids.push_back(std::make_pair((int)u->GetId(), u->GetCircuitDef()->GetCostM()));
	}
	s.bombM = 0.f;  // batch17e [STRIKE AA] what the package flies into
	for (auto& iv : s.ids) {
		s.bombM += iv.second;
	}
	s.aaN = s.aaF = 0;
	s.aaM = s.aaT = s.fM = 0.f;
	const float aaR = BarbEscEnv("BARB_AA_R", 1000.f), fR = BarbEscEnv("BARB_AA_FR", 2500.f);
	for (auto& kv : c->GetEnemyInfos()) {
		CEnemyInfo* e = kv.second;
		CCircuitDef* ed = e->GetCircuitDef();
		if (ed == nullptr) {
			continue;
		}
		const float d2 = e->GetPos().SqDistance2D(s.pos);
		if (ed->IsAbleToFly()) {
			if (ed->IsRoleAA() && (d2 < SQUARE(fR))) {
				s.aaF++;
				s.fM += ed->GetCostM();
			}
		} else if (ed->HasSurfToAir() && (d2 < SQUARE(aaR))) {
			s.aaN++;
			s.aaM += ed->GetCostM();
			s.aaT += ed->GetAirThreat();
		}
	}
}

#include <deque>  // batch17g
static std::map<int, std::deque<std::pair<float, float>>> barbAirRet;  // batch17g [AIR THROTTLE] (eco, bomber metal lost) per closed sortie
static std::map<int, std::deque<int>> barbAirRetF;  // batch17h: closing frame per sortie
struct SBarbTot { float eco = 0.f, lost = 0.f; int n = 0; };
static std::map<int, SBarbTot> barbTot;  // batch17h [GAME END] whole-game bomber totals
float BarbAirReturn(CCircuitAI* c, int* n)  // batch17g: eco destroyed per 100 bomber metal lost over the window (FactoryManager.cpp)
{
	std::deque<std::pair<float, float>>& q = barbAirRet[c->GetSkirmishAIId()];
	std::deque<int>& qf = barbAirRetF[c->GetSkirmishAIId()];  // batch17h: drop sorties older than BARB_THROTTLE_AGE s
	const int ageF = FRAMES_PER_SEC * (int)BarbEscEnv("BARB_THROTTLE_AGE", 300.f);
	while (!qf.empty() && !q.empty() && (c->GetLastFrame() - qf.front() > ageF)) {
		q.pop_front();
		qf.pop_front();
	}
	float eco = 0.f, lost = 0.f;
	for (const auto& pr : q) {
		eco += pr.first;
		lost += pr.second;
	}
	*n = (int)q.size();
	return 100.f * eco / std::max(lost, 1.f);
}

static void BarbStrikeClose(CCircuitAI* c, int frame)
{
	const int ai = c->GetSkirmishAIId();
	for (auto& kv : barbStrike) {
		SBarbStrike& s = kv.second;
		if ((kv.first.first != ai) || (s.open < 0) || (frame - s.open <= FRAMES_PER_SEC * 30)) {
			continue;
		}
		int lost = 0;
		float lostV = 0.f;
		for (auto& iv : s.ids) {
			if (c->GetTeamUnit(iv.first) == nullptr) {
				++lost;
				lostV += iv.second;
			}
		}
		c->LOG("[STRIKE RESULT] ai=%d t=%d:%02d mode=%d size=%d target=%s class=%s hp=%.0f eco=%.0f ecoN=%.0f all=%.0f lost=%d lostMetal=%.0f",
				ai, s.open / 1800, s.open % 1800 / 30, s.mode, s.size, s.tgt.c_str(), s.cls.c_str(), s.hp, s.eco, s.ecoN, s.all, lost, lostV);
		c->LOG("[STRIKE AA] ai=%d t=%d:%02d mode=%d size=%d bombM=%.0f aaN=%d aaM=%.0f aaT=%.0f fN=%d fM=%.0f lost=%d lostMetal=%.0f eco=%.0f all=%.0f",  // batch17e
				ai, s.open / 1800, s.open % 1800 / 30, s.mode, s.size, s.bombM, s.aaN, s.aaM, s.aaT, s.aaF, s.fM, lost, lostV, s.eco, s.all);
		{  // batch17g [AIR THROTTLE] rolling window
			std::deque<std::pair<float, float>>& q = barbAirRet[ai];
			q.push_back(std::make_pair(s.eco, lostV));
			std::deque<int>& qf = barbAirRetF[ai];  // batch17h
			qf.push_back(frame);
			SBarbTot& bt = barbTot[ai];
			bt.eco += s.eco;
			bt.lost += lostV;
			bt.n++;
			const size_t win = (size_t)std::max(3, (int)BarbEscEnv("BARB_THROTTLE_N", 10.f));
			while (q.size() > win) {
				q.pop_front();
				if (!qf.empty()) {
					qf.pop_front();
				}
			}
		}
		s.open = -1;
	}
}

void BarbStrikePoint(CCircuitAI* c, const AIFloat3& pos)  // BombTask.cpp: a bomber group engages here
{
	SBarbObj& o = barbObj[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	while (!o.strikes.empty() && (frame - o.strikes.front().first > FRAMES_PER_SEC * 20)) {
		o.strikes.pop_front();
	}
	for (auto& s : o.strikes) {
		if (s.second.SqDistance2D(pos) < SQUARE(300.f)) {
			s.first = frame;  // same spot, refresh
			return;
		}
	}
	o.strikes.push_back(std::make_pair(frame, pos));
}

static void BarbStrikeDisrupt(CCircuitAI* c, CEnemyInfo* e)  // EnemyDestroyed, any attacker (chain explosions too)
{
	if (!c->GetEnemyManager()->IsAirEndgame()) {
		return;
	}
	int cls;
	const float w = BarbObjClass(c, e->GetCircuitDef(), &cls);
	SBarbObj& o = barbObj[c->GetSkirmishAIId()];
	const int frame = c->GetLastFrame();
	const AIFloat3 p = e->GetPos();
	for (auto& kv : barbStrike) {  // batch16q [STRIKE RESULT] credit the open sortie whose target is near
		SBarbStrike& st = kv.second;
		if ((kv.first.first == c->GetSkirmishAIId()) && (st.open >= 0) && (frame - st.open <= FRAMES_PER_SEC * 30)
			&& (st.pos.SqDistance2D(p) < SQUARE(700.f)))
		{
			const float cost = (e->GetCircuitDef() != nullptr) ? e->GetCircuitDef()->GetCostM() : 0.f;
			st.all += cost;
			if (w > 0.f) {
				st.eco += cost;
				st.ecoN += 1.f;
			}
			break;
		}
	}
	for (auto& s : o.strikes) {
		if ((frame - s.first <= FRAMES_PER_SEC * 20) && (s.second.SqDistance2D(p) < SQUARE(700.f))) {
			const int k = (w > 0.f) ? cls : 0;
			o.n[k] += 1.f;
			o.v[k] += (e->GetCircuitDef() != nullptr) ? e->GetCircuitDef()->GetCostM() : 0.f;
			return;
		}
	}
}

static void BarbDisruptLog(CCircuitAI* c, int frame)
{
	SBarbObj& o = barbObj[c->GetSkirmishAIId()];
	if (frame < o.nextDisruptLog) {
		return;
	}
	o.nextDisruptLog = frame + FRAMES_PER_SEC * 120;
	std::string bd;  // batch16p [BOMB DMG] learned damage per pass
	char buf[128];
	for (const auto& kv : o.dmg) {
		const std::string dn(kv.first->GetDef()->GetName());
		snprintf(buf, sizeof(buf), " %s=%.0f/%.0f", dn.c_str(), kv.second[0], BarbBombEst(o, kv.first));
		bd += buf;
	}
	c->LOG("[BOMB DMG] ai=%d t=%d:%02d (type=passes/damage per pass)%s", c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, bd.c_str());
	c->LOG("[DISRUPT] ai=%d t=%d:%02d (n/metal) converter=%.0f/%.0f fusion=%.0f/%.0f energy=%.0f/%.0f nano=%.0f/%.0f mex=%.0f/%.0f"
			" factory=%.0f/%.0f commander=%.0f/%.0f other=%.0f/%.0f", c->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30,
			o.n[1], o.v[1], o.n[2], o.v[2], o.n[3], o.v[3], o.n[4], o.v[4], o.n[5], o.v[5], o.n[6], o.v[6], o.n[7], o.v[7], o.n[0], o.v[0]);
}

// ---- batch16n [PACKAGE] bombers launch together, not one by one
struct SBarbPkg {
	int start = -1, lastOrder = -FRAMES_PER_SEC * 60;
	bool launched = false;
};
static std::map<std::pair<int, const void*>, SBarbPkg> barbPkg;  // (ai, bomber task) batch16o
static std::map<int, bool> barbPkgCfg;
bool BarbPackageHold(CCircuitAI* c, const void* task, CCircuitUnit* leader, const std::set<CCircuitUnit*>& units, float maxPower)  // BombTask.cpp
{
	const int ai = c->GetSkirmishAIId();
	const bool off = BarbOffAI(c, "BARB_NO_PACKAGE");
	if (barbPkgCfg.find(ai) == barbPkgCfg.end()) {
		barbPkgCfg[ai] = true;
		c->LOG("[PACKAGE CFG] ai=%d on=%d", ai, off ? 0 : 1);
	}
	if ((leader == nullptr) || off || !c->GetEnemyManager()->IsAirEndgame()) {
		return false;
	}
	const int frame = c->GetLastFrame();
	SBarbPkg& p = barbPkg[std::make_pair(ai, task)];  // batch16o: per group
	if (p.launched) {
		return false;
	}
	if (p.start < 0) {
		p.start = frame;
	}
	const int base = (getenv("BARB_PACKAGE_MIN") != nullptr) ? std::max(1, atoi(getenv("BARB_PACKAGE_MIN"))) : 4;
	int objNeed = 0;  // batch16p: grow the package to what the best objective in reach needs
	(void)maxPower;  // batch16q: no waiting for a big objective (16p cost sorties)
	const int need = std::max(base, std::min(12, objNeed));
	const int holdSec = (need > base) ? 120 : 60;
	const int size = (int)units.size();
	const int pkgMin = std::max(1, std::min((int)BarbEscEnv("BARB_STRIKE_MIN", 1.f), need));  // batch17f: minimum package
	const bool pkgCap = (frame - p.start > FRAMES_PER_SEC * (int)BarbEscEnv("BARB_STRIKE_MINWAIT", 120.f));
	const bool full = (size >= need), late = (frame - p.start > FRAMES_PER_SEC * holdSec) && ((size >= pkgMin) || pkgCap);  // batch16p/17f
	bool escortWait = false;  // batch17b [ESCORT] a ready escorted package also waits for its wave
	if ((full || late) && (BarbStrikeMode(c, task) == 3)) {
		const bool ready = BarbEscortReady(c, task, leader, units);
		SBarbStrike& es = barbStrike[std::make_pair(ai, task)];
		if (es.escT0 < 0) {  // batch17d: the wait counts from when the package is ready
			es.escT0 = frame;
		}
		const int escWaited = frame - es.escT0;
		const bool escHave = (es.escTask != nullptr) && (es.escId >= 0);
		const char* escWhy = ready ? "ready"
				: (escWaited > FRAMES_PER_SEC * (int)BarbEscEnv("BARB_ESCORT_WAIT", 90.f)) ? "cap"
				: (!escHave && (escWaited > FRAMES_PER_SEC * (int)BarbEscEnv("BARB_ESCORT_GRACE", 20.f))) ? "noplan"
				: ((es.escD >= 0.f) && (escWaited > FRAMES_PER_SEC * 45) && (es.escD > BarbEscEnv("BARB_ESCORT_FAR", 3500.f))) ? "far"
				: nullptr;
		if (escWhy == nullptr) {
			escortWait = true;
		} else {
			if (!ready) {
				es.mode = 4;  // the wave never got there: flies plain
			}
			CEnemyInfo* eo = (es.escId >= 0) ? c->GetEnemyInfo(es.escId) : nullptr;
			const std::string on = ((eo != nullptr) && (eo->GetCircuitDef() != nullptr)) ? std::string(eo->GetCircuitDef()->GetDef()->GetName()) : std::string("none");
			c->LOG("[ESCORT] ai=%d t=%d:%02d %s waited=%ds size=%d wave=%d obj=%s", ai, frame / 1800, frame % 1800 / 30,
					ready ? "LAUNCH" : "TIMEOUT", (frame - p.start) / FRAMES_PER_SEC, size, es.escN, on.c_str());
			c->LOG("[ESCORT DIAG] ai=%d t=%d:%02d %s noWave=%d noObj=%d gone=%d far=%d minD=%.0f objR=%.0f readyR=%.0f", ai, frame / 1800, frame % 1800 / 30,
					ready ? "LAUNCH" : "TIMEOUT", es.escNoWave, es.escNoObj, es.escGone, es.escFar, es.escMinD,
					BarbEscEnv("BARB_ESCORT_OBJR", 3000.f), BarbEscEnv("BARB_ESCORT_R", 1600.f));  // batch17c/d
			c->LOG("[ESCORT END] ai=%d why=%s waited=%ds", ai, escWhy, escWaited / FRAMES_PER_SEC);  // batch17d
			es.escT0 = -1;
			es.escNoWave = es.escNoObj = es.escGone = es.escFar = 0;
			es.escMinD = -1.f;
		}
	}
	if ((full || late) && !escortWait) {
		c->LOG("[PKG] ai=%d t=%d:%02d size=%d need=%d min=%d waited=%ds why=%s", ai, frame / 1800, frame % 1800 / 30,  // batch17f
				size, need, pkgMin, (frame - p.start) / FRAMES_PER_SEC, full ? "full" : ((size >= pkgMin) ? "late" : "cap"));
		p.launched = true;
		c->LOG("[PACKAGE] ai=%d t=%d:%02d LAUNCH size=%d need=%d waited=%ds reason=%s objNeed=%d", ai, frame / 1800, frame % 1800 / 30,
				size, need, (frame - p.start) / FRAMES_PER_SEC, full ? "full" : "timeout", objNeed);  // batch16p
		c->LOG("[PACKAGE] ai=%d mode=%d", ai, BarbStrikeMode(c, task));  // batch16q
		return false;
	}
	if (frame - p.lastOrder >= FRAMES_PER_SEC * 5) {  // wait over our base
		p.lastOrder = frame;
		const AIFloat3& home = c->GetSetupManager()->GetBasePos();
		for (CCircuitUnit* u : units) {
			u->GetTravelAct()->StateWait();
			TRY_UNIT(c, u,
				u->CmdMoveTo(home, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
			)
		}
	}
	return true;
}

static void BarbScreenTick(CCircuitAI* c, int frame)
{
	const int ai = c->GetSkirmishAIId();
	SBarbScreen& s = barbScreen[ai];
	if (!s.cfgLogged) {
		s.cfgLogged = true;
		c->LOG("[SCREEN CFG] ai=%d on=%d", ai, BarbOffAI(c, "BARB_NO_SCREEN") ? 0 : 1);
		c->LOG("[OBJECTIVE CFG] ai=%d on=%d", ai, BarbOffAI(c, "BARB_NO_OBJECTIVE") ? 0 : 1);  // batch16o
	}
	if (s.ids.empty()) {
		return;
	}
	if (frame > s.until) {
		int alive = 0;
		for (int id : s.ids) {
			CCircuitUnit* u = c->GetTeamUnit(id);
			if ((u != nullptr) && (u->GetTask()->GetType() == IUnitTask::Type::PLAYER)) {
				ITaskModule* mgr = u->GetTask()->GetManager();
				mgr->AssignTask(u, mgr->GetIdleTask());
			}
			alive += (u != nullptr) ? 1 : 0;
		}
		c->LOG("[SCREEN] ai=%d t=%d:%02d END bombers=%d screen=%d lost=%d (%.0f metal) alive=%d", ai, frame / 1800, frame % 1800 / 30,
				s.bombers, s.sentNow, s.lostN, s.lostV, alive);
		s.ids.clear();
		return;
	}
	if (frame - s.lastOrder >= FRAMES_PER_SEC * 5) {  // keep them on the target
		s.lastOrder = frame;
		for (int id : s.ids) {
			CCircuitUnit* u = c->GetTeamUnit(id);
			if ((u != nullptr) && (u->GetTask()->GetType() == IUnitTask::Type::PLAYER)) {
				TRY_UNIT(c, u,
					u->CmdFightTo(s.to, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
				)
			}
		}
	}
}

// ---- batch17a [OP CHECK] log only: would a ground+air operation fire on this wave, and what AA is there
static float BarbSegDist(const AIFloat3& p, const AIFloat3& a, const AIFloat3& b)
{
	const float dx = b.x - a.x, dz = b.z - a.z;
	const float l2 = dx * dx + dz * dz;
	float t = (l2 > 1.f) ? (((p.x - a.x) * dx + (p.z - a.z) * dz) / l2) : 0.f;
	t = std::max(0.f, std::min(1.f, t));
	const float qx = a.x + t * dx - p.x, qz = a.z + t * dz - p.z;
	return sqrtf(qx * qx + qz * qz);
}
static std::map<std::pair<int, const void*>, AIFloat3> barbOpWave;
static std::map<int, int> barbOpNext;
static void BarbOpCheck(CCircuitAI* c, int frame)
{
	const int ai = c->GetSkirmishAIId();
	int& next = barbOpNext[ai];
	if ((frame < next) || !BarbOffAI(c, "BARB_OP_CHECK")) {  // opcheck: opt-in, too chatty to leave on
		return;
	}
	next = frame + FRAMES_PER_SEC * 10;
	const std::set<IFighterTask*>& tasks = c->GetMilitaryManager()->GetTasks(IFighterTask::FightType::ATTACK);
	if (tasks.empty()) {
		return;
	}
	const AIFloat3& home = c->GetSetupManager()->GetBasePos();
	int airPlants = 0, t2Air = 0;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if (d->IsMobile() || (d->GetMobileId() >= 0) || (c->GetFactoryManager()->GetFactoryDef(d) == nullptr)
			|| kv.second->GetUnit()->IsBeingBuilt())
		{
			continue;
		}
		++airPlants;
		const std::map<std::string, std::string> cp = d->GetDef()->GetCustomParams();
		auto it = cp.find("techlevel");
		t2Air += ((it != cp.end()) && (atoi(it->second.c_str()) >= 2)) ? 1 : 0;
	}
	CEconomyManager* em = c->GetEconomyManager();
	const float bank = em->GetMetalCur(), store = std::max(em->GetMetalStore(), 1.f);
	struct SE { AIFloat3 p; float cost; int age; std::string n; };
	std::vector<SE> eco, aa, blips;
	for (auto& kv : c->GetEnemyInfos()) {
		CEnemyInfo* e = kv.second;
		CCircuitDef* d = e->GetCircuitDef();
		if (e->IsHidden()) {
			continue;
		}
		if (d == nullptr) {
			blips.push_back({e->GetPos(), 0.f, 0, ""});
			continue;
		}
		if (d->IsAbleToFly()) {
			continue;
		}
		int cls;
		BarbObjClass(c, d, &cls);
		if ((cls == 1) || (cls == 3)) {
			eco.push_back({e->GetPos(), d->GetCostM(), 0, d->GetDef()->GetName()});
		}
		if (d->HasSurfToAir() && (cls != 7)) {
			aa.push_back({e->GetPos(), d->GetCostM(), (frame - e->GetData()->GetLastSeen()) / FRAMES_PER_SEC, ""});
		}
	}
	for (IFighterTask* t : tasks) {
		ISquadTask* sq = static_cast<ISquadTask*>(t);
		CCircuitUnit* leader = sq->GetLeader();
		if (leader == nullptr) {
			continue;
		}
		const AIFloat3 tgt = (sq->GetTarget() != nullptr) ? sq->GetTarget()->GetPos() : sq->GetPosition();
		if ((tgt.x < 0.f) || (tgt.SqDistance2D(home) < SQUARE(3000.f))) {
			continue;  // not heading out
		}
		auto wit = barbOpWave.find(std::make_pair(ai, (const void*)t));
		if ((wit != barbOpWave.end()) && (wit->second.SqDistance2D(tgt) < SQUARE(1500.f))) {
			continue;  // this push is logged already
		}
		barbOpWave[std::make_pair(ai, (const void*)t)] = tgt;
		const AIFloat3 lPos = leader->GetPos(frame);
		float minSpeed = 1e9f;
		int radar = 0;
		for (CCircuitUnit* u : sq->GetAssignees()) {
			minSpeed = std::min(minSpeed, u->GetCircuitDef()->GetSpeed());
			radar += u->GetCircuitDef()->IsRadar() ? 1 : 0;
		}
		// best energy/converter cluster near the wave's target
		const SE* top = nullptr;
		for (const SE& x : eco) {
			if ((x.p.SqDistance2D(tgt) < SQUARE(2000.f)) && ((top == nullptr) || (x.cost > top->cost))) {
				top = &x;
			}
		}
		const AIFloat3 obj = (top != nullptr) ? top->p : tgt;
		float objV = 0.f;
		for (const SE& x : eco) {
			objV += (x.p.SqDistance2D(obj) < SQUARE(600.f)) ? x.cost : 0.f;
		}
		int nAA = 0, onR = 0, offR = 0, appr = 0, nBl = 0;
		std::vector<int> ages;
		for (const SE& x : aa) {
			if (x.p.SqDistance2D(obj) < SQUARE(1500.f)) {
				++nAA;
				ages.push_back(x.age);
				(BarbSegDist(x.p, lPos, obj) < 450.f) ? ++onR : ++offR;
			} else if (BarbSegDist(x.p, home, obj) < 800.f) {
				++appr;
			}
		}
		for (const SE& x : blips) {
			nBl += (x.p.SqDistance2D(obj) < SQUARE(1500.f)) ? 1 : 0;
		}
		std::sort(ages.begin(), ages.end());
		const std::string tn = (sq->GetTarget() != nullptr && sq->GetTarget()->GetCircuitDef() != nullptr)
				? std::string(sq->GetTarget()->GetCircuitDef()->GetDef()->GetName()) : std::string("area");
		const float dist = lPos.distance2D(tgt);
		c->LOG("[OP CHECK] ai=%d t=%d:%02d wave=%d power=%.0f radar=%d dist=%.0f eta=%.0fs target=%s | airPlant=%d t2Air=%d bank=%.0f%% (%.0f)"
				" | obj=%s value=%.0f | AA near=%d onRoute=%d offRoute=%d blips=%d age=%ds approachAA=%d",
				ai, frame / 1800, frame % 1800 / 30, (int)sq->GetAssignees().size(), sq->GetAttackPower(), radar, dist,
				dist / std::max(minSpeed, 1.f), tn.c_str(), airPlants, t2Air, 100.f * bank / store, bank,
				(top != nullptr) ? top->n.c_str() : "none", objV, nAA, onR, offR, nBl, ages.empty() ? -1 : ages[ages.size() / 2], appr);
	}
}

// batch17o [CLEANUP] (17q) cleanup crews: every 15s find the richest safe wreck field and post an area-reclaim job
// (plus area-resurrect when we own rez bots). Builders join it like any job; it keeps cleaning nearby wrecks.
static void BarbCleanupTick(CCircuitAI* c, int frame)
{
	struct SField {
		AIFloat3 pos;
		int until;
		IBuilderTask* task;  // only compared against the live task set, never dereferenced unless found there
	};
	static std::map<int, std::vector<SField>> fields;
	static std::map<int, int> next;
	const int ai = c->GetSkirmishAIId();
	int& nx = next[ai];
	if (frame < nx) {
		return;
	}
	nx = frame + FRAMES_PER_SEC * 15;
	const char* vm = getenv("BARB_CLEANUP_MINUTE");
	const int startMin = (vm != nullptr) ? atoi(vm) : 8;
	if ((frame < FRAMES_PER_SEC * 60 * startMin) || BarbOffAI(c, "BARB_NO_CLEANUP")) {
		return;
	}
	CEconomyManager* em = c->GetEconomyManager();
	CBuilderManager* bm = c->GetBuilderManager();
	std::vector<SField>& fl = fields[ai];
	const std::set<IBuilderTask*>& live = bm->GetTasks(IBuilderTask::BuildType::RECLAIM);
	int onField = 0;
	for (auto it = fl.begin(); it != fl.end();) {
		if ((frame > it->until) || (live.find(it->task) == live.end())) {
			it = fl.erase(it);  // done, aborted or timed out: the slot opens for a new field
		} else {
			onField += (int)it->task->GetAssignees().size();
			++it;
		}
	}
	static std::map<int, int> lastStatus;
	int& ls = lastStatus[ai];
	if (frame - ls >= FRAMES_PER_SEC * 60) {
		ls = frame;
		c->LOG("[CLEANUP STATUS] ai=%d t=%d:%02d fields=%d workersOnFields=%d workers=%d metalIncome=%.1f", ai,
				frame / 1800, frame % 1800 / 30, (int)fl.size(), onField, (int)bm->GetWorkerCount(), em->GetAvgMetalIncome());
	}
	const int workers = (int)bm->GetWorkerCount();
	// batch17o4: builders pick jobs by distance, so far fields never get taken: send a crew directly
	const int crew = std::min(4, std::max(2, workers / 8));
	for (SField& f : fl) {
		const int have = (int)f.task->GetAssignees().size();
		if (have >= crew) {
			continue;
		}
		std::vector<std::pair<float, CCircuitUnit*>> cands;
		for (auto& kv : c->GetTeamUnits()) {
			CCircuitUnit* u = kv.second;
			CCircuitDef* d = u->GetCircuitDef();
			IUnitTask* t = u->GetTask();
			if ((d == nullptr) || (t == nullptr) || !u->IsFinished() || !d->IsMobile() || d->IsRoleComm()
				|| !d->IsAbleToReclaim() || u->IsAttrBase())
			{
				continue;
			}
			bool lowValue = (t->GetType() == IUnitTask::Type::IDLE);
			if (t->GetType() == IUnitTask::Type::BUILDER) {
				IBuilderTask* btask = static_cast<IBuilderTask*>(t);
				const IBuilderTask::BuildType bt = btask->GetBuildType();
				lowValue = (bt == IBuilderTask::BuildType::PATROL) || (bt == IBuilderTask::BuildType::GUARD)
						|| (bt == IBuilderTask::BuildType::WAIT);
				// batch17o5a: metal near empty -> a job not started yet (nothing placed) is worth less than the wrecks
				const bool metalLow = (em->GetMetalCur() < 0.1f * em->GetMetalStore());
				if (!lowValue && metalLow && (btask->GetTarget() == nullptr) && (btask->GetPriority() <= IUnitTask::Priority::NORMAL)
					&& (bt != IBuilderTask::BuildType::RECLAIM) && (bt != IBuilderTask::BuildType::REPAIR)
					&& (bt != IBuilderTask::BuildType::RESURRECT))
				{
					lowValue = true;
				}
			}
			if (!lowValue) {
				continue;
			}
			const float d2 = u->GetPos(frame).SqDistance2D(f.pos);
			if (d2 < SQUARE(5000.f)) {
				cands.push_back({d2, u});
			}
		}
		std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		int sent = 0;
		for (auto& cd : cands) {
			if (have + sent >= crew) {
				break;
			}
			if (!f.task->CanAssignTo(cd.second)) {
				continue;
			}
			const int uid = cd.second->GetId();
			IUnitTask* oldTask = cd.second->GetTask();
			IBuilderTask* ft = f.task;
			c->GetScheduler()->RunJobAfter(CScheduler::GameJob([c, uid, oldTask, ft]() {
				CCircuitUnit* unit = c->GetTeamUnit(uid);
				CBuilderManager* bm2 = c->GetBuilderManager();
				const std::set<IBuilderTask*>& live2 = bm2->GetTasks(IBuilderTask::BuildType::RECLAIM);
				if ((unit == nullptr) || (unit->GetTask() != oldTask) || (live2.find(ft) == live2.end())) {
					return;
				}
				bm2->AssignTask(unit, ft);
			}), 1);
			++sent;
		}
		if (sent > 0) {
			c->LOG("[CLEANUP CREW] ai=%d t=%d:%02d field=(%.0f,%.0f) sent=%d had=%d candidates=%d", ai, frame / 1800,
					frame % 1800 / 30, f.pos.x, f.pos.z, sent, have, (int)cands.size());
		}
	}
	const int cap = std::min(3, 1 + workers / 12);
	if (em->IsMetalFull() || (workers < 4) || ((int)fl.size() >= cap)) {
		return;
	}
	std::vector<std::pair<AIFloat3, float>> wrecks;
	c->GetCallback()->GetWreckMetal(wrecks, em->GetMetalRes()->GetResourceId(), 20.f);
	const float cell = 600.f;
	struct SCell {
		float m = 0.f, x = 0.f, z = 0.f;
		int n = 0;
		int seen = 0;
	};
	// batch17o2: wrecks are only visible in line of sight, so remember fields seen in the last 5 minutes
	static std::map<int, std::map<long, SCell>> memory;
	std::map<long, SCell>& cells = memory[ai];
	std::map<long, SCell> now;
	for (const auto& w : wrecks) {
		const long key = (long)(w.first.x / cell) * 100000L + (long)(w.first.z / cell);
		SCell& sc = now[key];
		sc.m += w.second;
		sc.x += w.first.x * w.second;
		sc.z += w.first.z * w.second;
		++sc.n;
		sc.seen = frame;
	}
	for (auto& kv : now) {
		cells[kv.first] = kv.second;
	}
	for (auto it = cells.begin(); it != cells.end();) {
		it = (frame - it->second.seen > FRAMES_PER_SEC * 300) ? cells.erase(it) : std::next(it);
	}
	if (cells.empty()) {
		return;
	}
	const char* vmin = getenv("BARB_CLEANUP_MIN");
	const float minField = (vmin != nullptr) ? (float)atof(vmin) : 300.f;  // batch17o5d: was 800
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	CThreatMap* threatMap = c->GetThreatMap();
	CInfluenceMap* inflMap = c->GetInflMap();
	float best = 0.f, bestM = 0.f;
	int bestN = 0;
	AIFloat3 bestPos = -RgtVector;
	for (auto& kv : cells) {
		const SCell& sc = kv.second;
		if (sc.m < minField) {
			continue;
		}
		AIFloat3 p(sc.x / sc.m, 0.f, sc.z / sc.m);
		CTerrainManager::CorrectPosition(p);
		bool taken = false;
		for (const SField& f : fl) {
			if (f.pos.SqDistance2D(p) < SQUARE(900.f)) {
				taken = true;
				break;
			}
		}
		if (taken || (threatMap->GetBuilderThreatAt(p) > 1.f) || (inflMap->GetEnemyInflAt(p) > INFL_EPS)) {  // batch17o2 memory
			continue;
		}
		const char* vr = getenv("BARB_CLEANUP_R");  // batch17o3: near home only, near fields win
		const float maxR = (vr != nullptr) ? (float)atof(vr) : 4500.f;
		const float dBase = p.distance2D(base);
		if (dBase > maxR) {
			continue;
		}
		const float score = sc.m / (1.f + dBase / 1500.f);
		if (score > best) {
			best = score;
			bestM = sc.m;
			bestN = sc.n;
			bestPos = p;
		}
	}
	if (!geom::is_valid(bestPos)) {
		return;
	}
	IBuilderTask* ft = bm->Enqueue(TaskB::Reclaim(IBuilderTask::Priority::HIGH, bestPos, bestM, FRAMES_PER_SEC * 240, 450.f));
	int rez = 0;
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if ((d != nullptr) && d->IsAbleToResurrect() && !d->IsBuilder()) {
			++rez;
		}
	}
	if (rez > 0) {
		bm->Enqueue(TaskB::Resurrect(IBuilderTask::Priority::HIGH, bestPos, bestM, FRAMES_PER_SEC * 240, 450.f));
	}
	fl.push_back({bestPos, frame + FRAMES_PER_SEC * 240, ft});
	cells.erase((long)(bestPos.x / cell) * 100000L + (long)(bestPos.z / cell));  // batch17o2: posted, forget it
	c->LOG("[CLEANUP] ai=%d t=%d:%02d field=(%.0f,%.0f) dist=%.0f metal=%.0f wrecks=%d rezBots=%d fields=%d workers=%d",
			ai, frame / 1800, frame % 1800 / 30, bestPos.x, bestPos.z, bestPos.distance2D(base), bestM, bestN, rez,
			(int)fl.size(), workers);
}

// batch17z [SCENARIO] [POS] test harness - REMOVE BEFORE UPSTREAM
static const char* BarbScenPreset(const std::string& fac, const std::string& name)
{
	static const std::map<std::string, const char*> presets = {
		{"arm:t1", "armmex*10 armwin*16 armsolar*4 armlab armvp armnanotc*4 armmakr*4 armestor "
				"@def armllt*4 armhlt armrl*2 armrad @army armpw*10 armham*6 armrock*4 armwar*4 armfido*2 armmark armaser armck*2"},
		{"arm:t2", "armmex*12 armfus*2 armadvsol*4 armlab armalab armnanotc*8 armmmkr*4 armestor armmstor "
				"@def armllt*4 armhlt*3 armrl*2 armcir*2 armarad armguard "
				"@army armzeus*6 armham*8 armmav*6 armfido*4 armfboy*2 armsnipe*2 armmark armaser*2 armack*2"},
		{"arm:fort", "armmex*8 armwin*16 armlab @def armllt*8 armhlt*3 armguard armrad armrl*2"},
		{"arm:army", "@army armpw*12 armham*6 armrock*4 armfido*3 armmark armaser"},
		{"arm:fatboy", "@army armfboy*2 armzeus*4 armmav*4 armaser armmark armack"},
		{"cor:t1", "cormex*10 corwin*16 corsolar*4 corlab corvp cornanotc*4 cormakr*4 corestor "
				"@def corllt*4 corhllt corrl*2 corrad @army corak*10 corthud*8 corstorm*4 corwolv*2 corvoyr corspec corck*2"},
		{"cor:t2", "cormex*12 corfus*2 coradvsol*4 corlab coralab cornanotc*8 cormmkr*4 corestor cormstor "
				"@def corllt*4 corhllt*3 corrl*2 cormadsam*2 corarad corpun "
				"@army corcan*6 corthud*8 corpyro*6 cormort*4 corsumo*2 corvoyr corspec*2 corack*2"},
		{"cor:fort", "cormex*8 corwin*16 corlab @def corllt*8 corhllt*3 corpun corrad corrl*2"},
		{"cor:army", "@army corak*12 corthud*6 corstorm*4 corwolv*3 corvoyr corspec"},
		{"cor:fatboy", "@army corsumo*2 corcan*4 corpyro*4 corspec corvoyr corack"},
	};
	auto it = presets.find(fac + ":" + name);
	return (it != presets.end()) ? it->second : nullptr;
}

static std::string BarbEnvAI(const char* key, int ai)
{
	const std::string k = std::string(key) + "_AI" + std::to_string(ai);
	const char* v = getenv(k.c_str());
	if (v == nullptr) {
		v = getenv(key);
	}
	return (v != nullptr) ? std::string(v) : std::string();
}

// batch18a [BO] build-order drill log - REMOVE BEFORE UPSTREAM
static bool BarbBoOn(int ai)
{
	const char* v = getenv("BARB_BOLOG");
	if ((v == nullptr) || (strcmp(v, "0") == 0)) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	return (std::string(",") + v + ",").find(",ai" + std::to_string(ai) + ",") != std::string::npos;
}
static char BarbBoCat(CCircuitAI* c, CCircuitDef* cd, springai::Resource* mRes, springai::Resource* eRes)
{
	springai::UnitDef* d = cd->GetDef();
	if (cd->IsRoleComm()) {
		return 'K';
	}
	if (cd->IsMobile()) {
		return cd->IsBuilder() ? 'C' : (cd->IsAttacker() ? 'A' : 'R');
	}
	if (c->GetFactoryManager()->GetFactoryDef(cd) != nullptr) {
		return 'F';
	}
	if (cd->IsMex()) {
		return 'M';
	}
	if (cd->IsAssist()) {
		return 'N';
	}
	if (d->GetMakesResource(mRes) > 0.f) {
		return 'X';
	}
	if (cd->IsWind() || (d->GetResourceMake(eRes) > 0.f) || (d->GetTidalResourceGenerator(eRes) > 0.f) || (d->GetUpkeep(eRes) < 0.f)) {
		return 'E';
	}
	if (cd->IsAttacker()) {
		return 'D';
	}
	if ((d->GetStorage(mRes) > 0.f) || (d->GetStorage(eRes) > 0.f)) {
		return 'S';
	}
	return 'R';
}
static void BarbBoTime(int frame, char* buf, size_t n)
{
	snprintf(buf, n, "%d:%02d.%d", frame / 1800, (frame / 30) % 60, (frame % 30) / 3);
}

std::string BarbBoMexStats(int ai);  // batch18b: EconomyManager.cpp
std::string BarbBoPickStats(int ai);  // batch18c: BuilderManager.cpp
static const char* BarbBoBuildName(IBuilderTask::BuildType bt)  // batch18b
{
	switch (bt) {
		case IBuilderTask::BuildType::FACTORY:   return "FACTORY";
		case IBuilderTask::BuildType::NANO:      return "NANO";
		case IBuilderTask::BuildType::STORE:     return "STORE";
		case IBuilderTask::BuildType::PYLON:     return "PYLON";
		case IBuilderTask::BuildType::ENERGY:    return "ENERGY";
		case IBuilderTask::BuildType::GEO:       return "GEO";
		case IBuilderTask::BuildType::GEOUP:     return "GEOUP";
		case IBuilderTask::BuildType::DEFENCE:   return "DEFENCE";
		case IBuilderTask::BuildType::BUNKER:    return "BUNKER";
		case IBuilderTask::BuildType::BIG_GUN:   return "BIGGUN";
		case IBuilderTask::BuildType::RADAR:     return "RADAR";
		case IBuilderTask::BuildType::SONAR:     return "SONAR";
		case IBuilderTask::BuildType::CONVERT:   return "CONVERT";
		case IBuilderTask::BuildType::MEX:       return "MEX";
		case IBuilderTask::BuildType::MEXUP:     return "MEXUP";
		case IBuilderTask::BuildType::REPAIR:    return "REPAIR";
		case IBuilderTask::BuildType::RECLAIM:   return "RECLAIM";
		case IBuilderTask::BuildType::RESURRECT: return "RESURRECT";
		case IBuilderTask::BuildType::RECRUIT:   return "RECRUIT";
		case IBuilderTask::BuildType::TERRAFORM: return "TERRAFORM";
		case IBuilderTask::BuildType::PATROL:    return "PATROL";
		case IBuilderTask::BuildType::GUARD:     return "GUARD";
		case IBuilderTask::BuildType::COMBAT:    return "COMBAT";
		case IBuilderTask::BuildType::WAIT:      return "WAITB";
		default: return "BOTHER";
	}
}

static bool BarbPosLogOn(int ai)
{
	const char* v = getenv("BARB_POSLOG");
	if ((v == nullptr) || (strcmp(v, "0") == 0)) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	return (std::string(",") + v + ",").find(",ai" + std::to_string(ai) + ",") != std::string::npos;
}

static std::map<int, std::vector<int>> barbScenIds;  // ai -> spawned unit ids

static void BarbScenarioSpawn(CCircuitAI* c, int frame, const std::string& spec)
{
	const int ai = c->GetSkirmishAIId();
	std::string fac = "arm";
	for (auto& kv : c->GetTeamUnits()) {
		CCircuitDef* d = kv.second->GetCircuitDef();
		if (d->IsRoleComm()) {
			fac = std::string(d->GetDef()->GetName()).substr(0, 3);
			break;
		}
	}
	std::string full;
	if ((spec.find('*') == std::string::npos) && (spec.find('@') == std::string::npos) && (spec.find(' ') == std::string::npos)) {
		size_t s = 0;
		while (s <= spec.size()) {
			size_t e = spec.find('+', s);
			if (e == std::string::npos) {
				e = spec.size();
			}
			const std::string name = spec.substr(s, e - s);
			const char* p = BarbScenPreset(fac, name);
			if (p == nullptr) {
				c->LOG("[SCENARIO] ai=%d unknown preset '%s' for faction %s", ai, name.c_str(), fac.c_str());
			} else {
				full += std::string(p) + " @eco ";
			}
			s = e + 1;
		}
	} else {
		full = spec;
	}
	Cheats* ch = c->GetCheats();
	ch->SetEnabled(true);
	if (ch->IsOnlyPassive()) {
		c->LOG("[SCENARIO] ai=%d cannot spawn: the engine only allows passive cheats (more than one player in the game)", ai);
		if (!c->IsCheating()) {
			ch->SetEnabled(false);
		}
		return;
	}
	const AIFloat3 base = c->GetSetupManager()->GetBasePos();
	AIFloat3 dir = CTerrainManager::GetTerrainCenter() - base;
	dir.y = 0.f;
	const float dl = std::sqrt(dir.x * dir.x + dir.z * dir.z);
	dir = (dl > 1.f) ? AIFloat3(dir.x / dl, 0.f, dir.z / dl) : AIFloat3(1.f, 0.f, 0.f);
	const AIFloat3 perp(-dir.z, 0.f, dir.x);
	CMap* map = c->GetMap();
	const CMetalData::Metals& spots = c->GetMetalManager()->GetSpots();
	std::vector<bool> spotUsed(spots.size(), false);
	std::string section = "eco";
	int nEco = 0, nDef = 0, nArmy = 0, skipped = 0, defIdx = 0, armyIdx = 0;
	AIFloat3 facPos = base;
	bool facSet = false;
	std::string missing;
	size_t s = 0;
	while (s < full.size()) {
		while ((s < full.size()) && std::isspace((unsigned char)full[s])) {
			++s;
		}
		size_t e = s;
		while ((e < full.size()) && !std::isspace((unsigned char)full[e])) {
			++e;
		}
		if (e == s) {
			break;
		}
		const std::string tok = full.substr(s, e - s);
		s = e;
		if (tok[0] == '@') {
			section = tok.substr(1);
			continue;
		}
		if ((tok.compare(0, 6, "metal=") == 0) || (tok.compare(0, 7, "energy=") == 0)) {
			const bool isM = (tok[0] == 'm');
			ch->GiveMeResource(isM ? c->GetEconomyManager()->GetMetalRes() : c->GetEconomyManager()->GetEnergyRes(),
					(float)atof(tok.c_str() + (isM ? 6 : 7)));
			continue;
		}
		const size_t star = tok.find('*');
		const std::string name = tok.substr(0, star);
		const int count = (star == std::string::npos) ? 1 : std::max(0, atoi(tok.c_str() + star + 1));
		CCircuitDef* cd = c->GetCircuitDef(name.c_str());
		if (cd == nullptr) {
			missing += name + ",";
			skipped += count;
			continue;
		}
		UnitDef* ud = cd->GetDef();
		const bool isFac = !cd->IsMobile() && cd->IsBuilder() && !cd->IsAssist();
		for (int k = 0; k < count; ++k) {
			AIFloat3 pos(-1.f, 0.f, 0.f);
			if (cd->IsMex()) {
				int best = -1;
				float bestD = std::numeric_limits<float>::max();
				for (size_t i = 0; i < spots.size(); ++i) {
					if (spotUsed[i] || !map->IsPossibleToBuildAt(ud, spots[i].position, 0)) {
						continue;
					}
					const float d = spots[i].position.SqDistance2D(base);
					if (d < bestD) {
						bestD = d;
						best = (int)i;
					}
				}
				if (best >= 0) {
					spotUsed[best] = true;
					pos = spots[best].position;
				}
			} else if (section == "army") {
				const int row = armyIdx / 8, col = armyIdx % 8;
				++armyIdx;
				pos = base + dir * (350.f + row * 60.f) + perp * ((col - 3.5f) * 60.f);
				CTerrainManager::CorrectPosition(pos);
			} else if (section == "def") {
				const int ring = defIdx / 7, slot = defIdx % 7;
				++defIdx;
				const float ang = (slot - 3) * 0.32f + ring * 0.16f;
				const AIFloat3 d2(dir.x * std::cos(ang) - dir.z * std::sin(ang), 0.f, dir.x * std::sin(ang) + dir.z * std::cos(ang));
				AIFloat3 want = base + d2 * (550.f + ring * 150.f);
				CTerrainManager::CorrectPosition(want);
				pos = map->FindClosestBuildSite(ud, want, 400.f, 2, 0);
			} else {
				pos = map->FindClosestBuildSite(ud, (cd->IsAssist() && facSet) ? facPos : base, 1200.f, isFac ? 4 : 2, 0);
			}
			if (pos.x < 0.f) {
				++skipped;
				continue;
			}
			const int id = ch->GiveMeUnit(ud, pos);
			if (id <= 0) {
				++skipped;
				continue;
			}
			barbScenIds[ai].push_back(id);
			if (isFac && !facSet) {
				facPos = pos;
				facSet = true;
			}
			if (section == "army") {
				++nArmy;
			} else if (section == "def") {
				++nDef;
			} else {
				++nEco;
			}
		}
	}
	if (!c->IsCheating()) {
		ch->SetEnabled(false);
	}
	c->LOG("[SCENARIO] ai=%d frame=%d faction=%s spawned eco=%d def=%d army=%d skipped=%d missing=%s spec=%s", ai, frame,
			fac.c_str(), nEco, nDef, nArmy, skipped, missing.empty() ? "-" : missing.c_str(), spec.c_str());
}

static void BarbScenarioTick(CCircuitAI* c, int frame)
{
	const int ai = c->GetSkirmishAIId();
	static std::map<int, int> stage;
	int& st = stage[ai];
	const char* fv = getenv("BARB_SCENARIO_FRAME");
	const int at = (fv != nullptr) ? std::max(1, atoi(fv)) : 60;
	if ((st == 0) && (frame >= at)) {
		st = 1;
		const std::string spec = BarbEnvAI("BARB_SCENARIO", ai);
		if (!spec.empty() && (spec != "-") && (spec != "0")) {
			BarbScenarioSpawn(c, frame, spec);
		}
	} else if ((st == 1) && (frame >= at + FRAMES_PER_SEC * 10)) {
		st = 2;
		const std::vector<int>& ids = barbScenIds[ai];
		if (!ids.empty()) {
			int alive = 0, withTask = 0, idle = 0;
			for (int id : ids) {
				CCircuitUnit* u = c->GetTeamUnit(id);
				if (u == nullptr) {
					continue;
				}
				++alive;
				IUnitTask* t = u->GetTask();
				if ((t == nullptr) || (t->GetType() == IUnitTask::Type::IDLE) || (t->GetType() == IUnitTask::Type::NIL)) {
					++idle;
				} else {
					++withTask;
				}
			}
			c->LOG("[SCENARIO CHECK] ai=%d spawned=%d alive=%d withTask=%d idleOrNone=%d", ai, (int)ids.size(), alive, withTask, idle);
		}
	}

	if (!BarbPosLogOn(ai)) {
		return;
	}
	static std::map<int, bool> cfgDone;
	if (!cfgDone[ai]) {
		cfgDone[ai] = true;
		const AIFloat3& b = c->GetSetupManager()->GetBasePos();
		c->LOG("[POS CFG] ai=%d w=%d h=%d base=%.0f,%.0f", ai, CTerrainManager::GetTerrainWidth(), CTerrainManager::GetTerrainHeight(), b.x, b.z);
	}
	const bool mob = (frame % (FRAMES_PER_SEC * 2) == ai % (FRAMES_PER_SEC * 2));
	const bool bld = (frame % (FRAMES_PER_SEC * 30) == ai % (FRAMES_PER_SEC * 2));
	if (!mob && !bld) {
		return;
	}
	std::string line;
	int n = 0, part = 0;
	char buf[96];
	auto flush = [&](const char* tag) {
		if (!line.empty()) {
			c->LOG("[%s] ai=%d f=%d p=%d %s", tag, ai, frame, part++, line.c_str());
			line.clear();
		}
	};
	for (int pass = 0; pass < 2; ++pass) {
		if ((pass == 0 && !mob) || (pass == 1 && !bld)) {
			continue;
		}
		const char* tag = (pass == 0) ? "POS" : "POSB";
		part = 0;
		for (auto& kv : c->GetTeamUnits()) {
			CCircuitUnit* u = kv.second;
			CCircuitDef* d = u->GetCircuitDef();
			if (d->IsMobile() != (pass == 0)) {
				continue;
			}
			const AIFloat3& p = u->GetPos(frame);
			if (pass == 0) {
				char tc = '-';
				IUnitTask* t = u->GetTask();
				if (t != nullptr) {
					switch (t->GetType()) {
						case IUnitTask::Type::BUILDER: tc = 'b'; break;
						case IUnitTask::Type::FACTORY: tc = 'f'; break;
						case IUnitTask::Type::RETREAT: tc = 'r'; break;
						case IUnitTask::Type::IDLE:    tc = 'i'; break;
						case IUnitTask::Type::WAIT:    tc = 'w'; break;
						case IUnitTask::Type::PLAYER:  tc = 'p'; break;
						case IUnitTask::Type::FIGHTER: tc = (char)('A' + (int)static_cast<IFighterTask*>(t)->GetFightType()); break;
						default: tc = 'n'; break;
					}
				}
				const float hp = std::max(0.f, std::min(1.f, u->GetHealthPercent()));
				snprintf(buf, sizeof(buf), "%d,%d,%.0f,%.0f,%.0f,%c;", u->GetId(), d->GetId(), p.x, p.z, hp * 100.f, tc);
			} else {
				snprintf(buf, sizeof(buf), "%d,%d,%.0f,%.0f;", u->GetId(), d->GetId(), p.x, p.z);
			}
			line += buf;
			++n;
			if (line.size() > 800) {
				flush(tag);
			}
		}
		flush(tag);
	}
}

static void BarbMeasureTick(CCircuitAI* c, int frame)
{
	if ((frame <= 0) || ((frame + c->GetSkirmishAIId() * 7) % FRAMES_PER_SEC != 0)) {
		return;  // once a second, staggered per AI
	}
	const int ai = c->GetSkirmishAIId();
	SBarbMeasure& m = barbMeasure[ai];
	BarbScreenTick(c, frame);  // batch16k [SCREEN]
	BarbDisruptLog(c, frame);  // batch16o [DISRUPT]
	BarbStrikeClose(c, frame);  // batch16q [STRIKE RESULT]
	BarbOpCheck(c, frame);  // batch17a [OP CHECK]
	BarbCleanupTick(c, frame);  // batch17o [CLEANUP]
	const AIFloat3& base = c->GetSetupManager()->GetBasePos();
	for (auto& kv : c->GetEnemyInfos()) {
		CEnemyInfo* e = kv.second;
		CCircuitDef* d = e->GetCircuitDef();
		if (e->IsHidden() || (d == nullptr) || !d->IsMobile() || !d->IsAttacker()) {
			continue;
		}
		m.lastSeenAny = frame;
		if (e->GetPos().SqDistance2D(base) < SQUARE(3000.f)) {
			m.lastSeenNear = frame;
			break;
		}
	}
	float homePow = 0.f, usedPow = 0.f;  // batch13 [LEAK RESP]
	if (!m.leaks.empty()) {
		homePow = BarbArmyNear(c, base, BARB_LEAK_RING, frame);
		for (const SBarbLeak& ol : m.leaks) {
			usedPow += ol.respPow;
		}
	}
	for (auto it = m.leaks.begin(); it != m.leaks.end();) {
		SBarbLeak& l = *it;
		if (l.ownNear <= 0.f) {  // batch16 last hit of a real leak
			m.lastRealLeak = std::max(m.lastRealLeak, l.lastHit);
		}
		int n = 0;
		float sp = 0.f;
		const float raidNow = BarbRaidNear(c, l.lastPos, 700.f, &n, &sp);
		l.peakPow = std::max(l.peakPow, raidNow);
		if ((l.resp < 0) && (BarbArmyNear(c, l.lastPos, 500.f, frame) > 0.f)) {
			l.resp = frame;
		}
		BarbLeakRespond(c, l, frame, raidNow, homePow, usedPow, m.lastProd);  // batch13 [LEAK RESP]
		if (frame - l.lastHit > FRAMES_PER_SEC * 20) {
			c->LOG("[LEAK END] ai=%d id=%d t=%d:%02d dur=%d resp=%d hits=%d lost=%d lostValue=%.0f killed=%d killValue=%.0f peakRaid=%.0f ownNear=%.0f owner=%d attacker=%s sent=%d",
					ai, l.id, frame / 1800, frame % 1800 / 30, (l.lastHit - l.start) / FRAMES_PER_SEC,
					(l.resp < 0) ? -1 : (l.resp - l.start) / FRAMES_PER_SEC, l.hits, l.lostN, l.lostV, l.killN, l.killV,
					l.peakPow, l.ownNear, l.owner, l.who.c_str(), l.respSent);
			BarbLeakPorc(c, l, frame, m.lastPorc);  // batch14 [LEAK PORC]
			BarbLeakRelease(c, l);  // batch13 [LEAK RESP]
			it = m.leaks.erase(it);
		} else {
			++it;
		}
	}
	while (!m.lost.empty() && (frame - m.lost.front().first > FRAMES_PER_SEC * 180)) {
		m.lost.pop_front();
	}
	while (!m.killed.empty() && (frame - m.killed.front().first > FRAMES_PER_SEC * 180)) {
		m.killed.pop_front();
	}
	COpponentHeatMap* hm = c->GetMapManager()->GetHeatMap();
	if (frame >= m.nextConf) {
		const int min = frame / (FRAMES_PER_SEC * 60);
		const char phase = (min < 8) ? 'E' : (min < 25) ? 'M' : 'L';
		const int win = (phase == 'E') ? 45 : (phase == 'M') ? 90 : 180;
		m.nextConf = frame + FRAMES_PER_SEC * ((phase == 'E') ? 30 : 60);
		float lostV = 0.f, killV = 0.f;
		for (auto& p : m.lost) {
			if (frame - p.first <= win * FRAMES_PER_SEC) {
				lostV += p.second;
			}
		}
		for (auto& p : m.killed) {
			if (frame - p.first <= win * FRAMES_PER_SEC) {
				killV += p.second;
			}
		}
		const CCombatTask::SHomeReserve hs = CCombatTask::GetHomeReserve(c);
		const float income = c->GetEconomyManager()->GetAvgMetalIncome();
		const float danger = hs.threat / (hs.threat + hs.army + 1.f);
		const float calm = (m.lastBaseHit < 0) ? 999.f : (frame - m.lastBaseHit) / float(FRAMES_PER_SEC);
		const float seenNear = (m.lastSeenNear < 0) ? -1.f : (frame - m.lastSeenNear) / float(FRAMES_PER_SEC);
		const float seenAny = (m.lastSeenAny < 0) ? -1.f : (frame - m.lastSeenAny) / float(FRAMES_PER_SEC);
		const float w = c->GetMap()->GetWidth() * SQUARE_SIZE;
		const float h = c->GetMap()->GetHeight() * SQUARE_SIZE;
		const float diag = std::sqrt(w * w + h * h);
		int rivals = 0;
		float nearest = -1.f, pressure = 0.f;
		if (hm != nullptr) {
			hm->GetExposure(base, 0.35f * diag, 3000.f, &rivals, &nearest, &pressure);
		}
		const float lossRate = lostV / std::max(100.f, income * win * 0.5f);
		const float stale = ((seenAny >= 0.f) && (seenAny <= win)) ? 1.f : 0.7f;  // seeing nobody is not proof of safety
		const float conf = (1.f - danger) * (1.f - danger) * std::exp(-lossRate)
				* (0.5f + 0.5f * std::min(1.f, calm / win)) * stale;
		int units = 0;
		for (auto& kv : c->GetTeamUnits()) {
			units += BarbIsArmy(kv.second->GetCircuitDef()) ? 1 : 0;
		}
		const int sw = BarbTaskSwitches(ai);
		c->LOG("[CONF LOG] ai=%d min=%d phase=%c conf=%.2f danger=%.2f threat=%.0f army=%.0f lost=%.0f killed=%.0f win=%d calm=%.0f seenNear=%.0f seenAny=%.0f stale=%.1f rivals=%d nearest=%.0f pressure=%.0f income=%.1f units=%d switches=%d",
				ai, min, phase, conf, danger, hs.threat, hs.army, lostV, killV, win, calm, seenNear, seenAny, stale,
				rivals, nearest, pressure, income, units, sw - m.lastSwitches);
		m.lastSwitches = sw;
		m.prevConf = m.lastConf;  // batch15 [PROJECT]
		m.lastConf = conf;
	}
	if (frame >= m.nextOpp) {
		m.nextOpp = frame + FRAMES_PER_SEC * 120;
		std::map<int, std::array<int, 3>> known;  // allyTeam -> {AA, eco buildings, open eco}
		std::map<int, std::vector<AIFloat3>> armed, eco;
		for (auto& kv : c->GetEnemyInfos()) {
			CEnemyInfo* e = kv.second;
			CCircuitDef* d = e->GetCircuitDef();
			if (d == nullptr) {
				continue;
			}
			const int a = e->GetAllyTeam();
			if (!d->IsAbleToFly() && d->IsAttacker() && d->HasSurfToAir()) {
				known[a][0]++;
			}
			if (!d->IsMobile()) {
				(d->IsAttacker() ? armed : eco)[a].push_back(e->GetPos());
			}
		}
		for (auto& kv : eco) {
			known[kv.first][1] = kv.second.size();
			const std::vector<AIFloat3>& guns = armed[kv.first];
			for (const AIFloat3& p : kv.second) {
				bool covered = false;
				for (const AIFloat3& g : guns) {
					if (g.SqDistance2D(p) < SQUARE(600.f)) {
						covered = true;
						break;
					}
				}
				known[kv.first][2] += covered ? 0 : 1;
			}
		}
		for (auto& kv : m.opp) {
			known[kv.first];
		}
		std::string line;
		char buf[160];
		for (auto& kv : known) {
			const std::array<float, 4> r = m.opp.count(kv.first) ? m.opp[kv.first] : std::array<float, 4>{0.f, 0.f, 0.f, 0.f};
			snprintf(buf, sizeof(buf), " a%d:k=%.0f/%.0f,l=%.0f/%.0f,aa=%d,eco=%d,open=%d", kv.first, r[0], r[1], r[2], r[3],
					kv.second[0], kv.second[1], kv.second[2]);
			line += buf;
		}
		float fdist = -1.f;
		const int focus = (hm != nullptr) ? hm->GetFocusOpponent(base, &fdist) : -1;
		c->LOG("[OPP LOG] ai=%d min=%d focus=%d focusDist=%.0f%s", ai, frame / (FRAMES_PER_SEC * 60), focus, fdist, line.c_str());
	}
	BarbProjectTick(c, m, frame);  // batch15 [PROJECT]
	if (c->GetEnemyManager()->IsAirEndgame()) {  // batch16 [AIR END TALLY] aircraft built during the air endgame
		const bool first = !m.airEndSeen;
		m.airEndSeen = true;
		for (auto& kv : c->GetTeamUnits()) {
			CCircuitDef* d = kv.second->GetCircuitDef();
			if (!d->IsAbleToFly() || !(d->IsAttacker() || d->IsRoleBomber()) || !kv.second->IsFinished()) {
				continue;
			}
			if (first) {
				m.airPre.insert(kv.first);
			} else if ((m.airPre.count(kv.first) == 0) && m.airIds.insert(kv.first).second) {
				const std::string n(d->GetDef()->GetName());  // batch16e [AIR END MIX]
				m.airName[kv.first] = n;
				m.airMix[n][0] += 1.f;
			}
		}
	}
	for (int id : m.airIds) {  // batch16j [BOMB LOG2] last target, start of retreat
		CCircuitUnit* u = c->GetTeamUnit(id);
		IUnitTask* t = (u != nullptr) ? u->GetTask() : nullptr;
		if (t == nullptr) {
			continue;
		}
		SBarbAirTrack& tr = m.airTrack[id];
		if (t->GetType() == IUnitTask::Type::FIGHTER) {
			tr.retreatFrame = -1;
			CEnemyInfo* te = static_cast<IFighterTask*>(t)->GetTarget();
			if (te != nullptr) {
				tr.tgt = (te->GetCircuitDef() != nullptr) ? std::string(te->GetCircuitDef()->GetDef()->GetName()) : std::string("unknown");
				tr.tgtPos = te->GetPos();
				tr.tgtFrame = frame;
			}
		} else if ((t->GetType() == IUnitTask::Type::RETREAT) && (tr.retreatFrame < 0)) {
			tr.retreatFrame = frame;
			tr.retreatPos = u->GetPos(frame);
			tr.retreatHp = u->GetHealthPercent();
		}
	}
	if (!m.airIds.empty() && (frame >= m.nextAirTally)) {
		m.nextAirTally = frame + FRAMES_PER_SEC * 120;
		int alive = 0;
		for (int id : m.airIds) {
			alive += (c->GetTeamUnit(id) != nullptr) ? 1 : 0;
		}
		CEconomyManager* em = c->GetEconomyManager();
		c->LOG("[AIR END TALLY] ai=%d t=%d:%02d built=%d alive=%d killed=%d/%.0f lost=%d/%.0f metal=%.0f/%.0f income=%.0f",
				ai, frame / 1800, frame % 1800 / 30, (int)m.airIds.size(), alive, m.airKillN, m.airKillV, m.airLostN, m.airLostV,
				em->GetMetalCur(), em->GetMetalStore(), em->GetAvgMetalIncome());
		std::string mix, kil;  // batch16e
		char buf[160];
		for (const auto& e : m.airMix) {
			snprintf(buf, sizeof(buf), " %s=%.0f/%.0f/%.0f/%.0f/%.0f", e.first.c_str(), e.second[0], e.second[1], e.second[2], e.second[3], e.second[4]);
			mix += buf;
		}
		for (const auto& e : m.airKillers) {
			snprintf(buf, sizeof(buf), " %s=%.0f/%.0f", e.first.c_str(), e.second[0], e.second[1]);
			kil += buf;
		}
		c->LOG("[AIR END MIX] ai=%d t=%d:%02d (type=built/lost/lostMetal/kills/killMetal)%s", ai, frame / 1800, frame % 1800 / 30, mix.c_str());
		c->LOG("[AIR END KILLERS] ai=%d t=%d:%02d (enemy=kills/metal)%s", ai, frame / 1800, frame % 1800 / 30, kil.c_str());
	}
}
// ---- end batch12 helpers

#define ACTION_UPDATE_RATE	32
#define RELEASE_RESIGN		100
#define RELEASE_SIDE		200
#define RELEASE_CONFIG		201
#define RELEASE_SCRIPT		202
#define RELEASE_COMMANDER	203
#define RELEASE_CORRUPTED	204
#ifdef CIRCUIT_PROFILING
	#define TRACY_TOPIC(txt, topic)	\
		ZoneScopedN(txt);	\
		ZoneName(CProfiler::GetInstance().GetEvent ## topic ## Name(skirmishAIId),	\
				CProfiler::GetInstance().GetEvent ## topic ## Size(skirmishAIId))
	#define TRACY_TOPIC_UNIT(txt, topic, unit)	\
		TRACY_TOPIC(txt, topic);	\
		ZoneValue(unit)
#else
	#define TRACY_TOPIC(txt, topic)
	#define TRACY_TOPIC_UNIT(txt, topic, unit)
#endif

/*
 * Почему-то всегда
 * Так незыблемы цели:
 * Разрушать города,
 * Видеть в братьях мишени...
 */
constexpr char version[]{"1.6.30"};
constexpr uint32_t VERSION_SAVE = 5;

std::unique_ptr<CGameAttribute> CCircuitAI::gameAttribute(nullptr);
unsigned int CCircuitAI::gaCounter = 0;
// HAX to fix event sequence UnitCreated=>UnitDestroyed=>UnitFinished within single frame
std::set<ICoreUnit::Id> destroyed;  // in current frame, between Update events

CCircuitAI::CCircuitAI(OOAICallback* clb)
		: eventHandler(&CCircuitAI::HandleGameEvent)
		, economy(nullptr)
		, metalRes(nullptr)
		, energyRes(nullptr)
		, allyTeam(nullptr)
		, isAllyTeamInit(false)
		, actionIterator(0)
		, isCheating(false)
		, isAllyAware(true)
		, isCommMerge(true)
		, isAllyBaseAvoid(true)
		, isInitialized(false)
		, isSavegame(false)
		, isLoadSave(false)
		, isResigned(false)
		, isSlave(false)
		// NOTE: assert(lastFrame != -1): CCircuitUnit initialized with -1
		//       and lastFrame check will misbehave until first update event.
		, lastFrame(-2)
		, skirmishAIId(clb->GetSkirmishAIId())
		, sideId(0)
		, callback(std::unique_ptr<COOAICallback>(new COOAICallback(clb)))
		, engine(nullptr)
		, cheats(std::unique_ptr<Cheats>(clb->GetCheats()))
		, log(std::unique_ptr<Log>(clb->GetLog()))
		, game(std::unique_ptr<Game>(clb->GetGame()))
		, map(nullptr)
		, lua(std::unique_ptr<Lua>(clb->GetLua()))
		, pathing(std::unique_ptr<Pathing>(clb->GetPathing()))
		, drawer(nullptr)
		, skirmishAI(std::unique_ptr<SkirmishAI>(clb->GetSkirmishAI()))
		, unitAPI(nullptr)
		, script(nullptr)
		, category({0})
#ifdef DEBUG_VIS
		, debugDrawer(nullptr)
#endif
{
	ownerTeamId = teamId = skirmishAI->GetTeamId();
	team = std::unique_ptr<Team>(WrappTeam::GetInstance(skirmishAIId, teamId));
	allyTeamId = game->GetMyAllyTeam();
}

CCircuitAI::~CCircuitAI()
{
	if (isInitialized) {
		Release(0);
	}
}

int CCircuitAI::HandleEvent(int topic, const void* data)
{
	return (this->*eventHandler)(topic, data);
}

void CCircuitAI::NotifyGameEnd()
{
	eventHandler = &CCircuitAI::HandleEndEvent;
}

void CCircuitAI::NotifyResign()
{
	economy = callback->GetEconomy();
	metalRes = callback->GetResourceByName(RES_NAME_METAL);
	energyRes = callback->GetResourceByName(RES_NAME_ENERGY);
	eventHandler = &CCircuitAI::HandleResignEvent;
}

void CCircuitAI::Resign(int newTeamId)
{
	std::vector<Unit*> migrants;
	auto allTeamUnits = callback->GetTeamUnits();
	for (Unit* u : allTeamUnits) {
		migrants.push_back(u);
	}
	economy->SendUnits(migrants, newTeamId);
	utils::free_clear(allTeamUnits);
	allyTeam->ForceUpdateFriendlyUnits();

	ownerTeamId = newTeamId;
	isResigned = true;
}

void CCircuitAI::MobileSlave(int newTeamId)
{
	std::vector<Unit*> migrants;
	std::vector<CCircuitUnit*> clean;
	for (auto& kv : teamUnits) {
		CCircuitUnit* unit = kv.second;
		// NOTE: springai::Economy::SendUnits won't send unfinished nanoframes,
		//       and it does cause issues when UnitFinished arrives
		//       but UnitDestroyed already cleaned its data.
		if (unit->GetCircuitDef()->IsMobile()
			&& !unit->GetCircuitDef()->IsRoleBuilder()
			&& !unit->GetUnit()->IsBeingBuilt())
		{
			migrants.push_back(unit->GetUnit());
			clean.push_back(unit);
		}
	}
	economy->SendUnits(migrants, newTeamId);
	// NOTE: How to check actually sent units? see note above why it matters.
	for (CCircuitUnit* unit : clean) {
		UnitDestroyed(unit, nullptr);
		UnregisterTeamUnit(unit);
	}
	allyTeam->ForceUpdateFriendlyUnits();

	ownerTeamId = newTeamId;
	isSlave = true;
}

int CCircuitAI::HandleGameEvent(int topic, const void* data)
{
	int ret = ERROR_UNKNOWN;

	switch (topic) {
		case EVENT_INIT: {
			TRACY_TOPIC("EVENT_INIT", Init);

			struct SInitEvent* evt = (struct SInitEvent*)data;
			try {
				ret = this->Init(evt->skirmishAIId, evt->callback);
			} catch (const CException& e) {
				Release(RELEASE_CORRUPTED);
				LOG("Exception: %s", e.what());
				NotifyGameEnd();
				ret = 0;
			} catch (const std::exception& e) {
				Release(RELEASE_CORRUPTED);
				LOG("Lib exception: %s", e.what());
				ret = ERROR_INIT;  // non-zero value deletes AI
			} catch (...) {
				Release(RELEASE_CORRUPTED);  // DestroyGameAttribute
				LOG("Unknown exception");
				ret = ERROR_INIT;  // non-zero value deletes AI
			}
			return ret;
		} break;
		case EVENT_RELEASE: {
			TRACY_TOPIC("EVENT_RELEASE", Release);

			struct SReleaseEvent* evt = (struct SReleaseEvent*)data;
			ret = this->Release(evt->reason);
		} break;
		case EVENT_UPDATE: {
			FrameMarkNamed(CProfiler::GetInstance().GetEventUpdateName(skirmishAIId));
			TRACY_TOPIC("EVENT_UPDATE", Update);

			struct SUpdateEvent* evt = (struct SUpdateEvent*)data;
			ret = this->Update(evt->frame);
		} break;
		case EVENT_MESSAGE: {
			TRACY_TOPIC("EVENT_MESSAGE", Message);

			struct SMessageEvent* evt = (struct SMessageEvent*)data;
			ret = this->Message(evt->player, evt->message);
		} break;
		case EVENT_UNIT_CREATED: {
			struct SUnitCreatedEvent* evt = (struct SUnitCreatedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_CREATED", UnitCreated, evt->unit);

			CCircuitUnit* builder = GetTeamUnit(evt->builder);
			CCircuitUnit* unit = GetOrRegTeamUnit(evt->unit);
			ret = (unit != nullptr) ? this->UnitCreated(unit, builder) : ERROR_UNIT_CREATED;
		} break;
		case EVENT_UNIT_FINISHED: {
			struct SUnitFinishedEvent* evt = (struct SUnitFinishedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_FINISHED", UnitFinished, evt->unit);

			if (destroyed.find(evt->unit) == destroyed.end()) {  // prevents UnitCreated=>UnitDestroyed=>UnitFinished
				// Lua might call SetUnitHealth within eventHandler.UnitCreated(this, builder);
				// and trigger UnitFinished before eoh->UnitCreated(*this, builder);
				// @see rts/Sim/Units/Unit.cpp CUnit::PostInit
				CCircuitUnit* unit = GetOrRegTeamUnit(evt->unit);
				ret = (unit != nullptr) ? this->UnitFinished(unit) : ERROR_UNIT_FINISHED;
			} else {
				ret = 0;
			}
		} break;
		case EVENT_UNIT_IDLE: {
			struct SUnitIdleEvent* evt = (struct SUnitIdleEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_IDLE", UnitIdle, evt->unit);

			CCircuitUnit* unit = GetTeamUnit(evt->unit);
			ret = (unit != nullptr) ? this->UnitIdle(unit) : ERROR_UNIT_IDLE;
		} break;
		case EVENT_UNIT_MOVE_FAILED: {
			struct SUnitMoveFailedEvent* evt = (struct SUnitMoveFailedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_MOVE_FAILED", UnitMoveFailed, evt->unit);

			CCircuitUnit* unit = GetTeamUnit(evt->unit);
			ret = (unit != nullptr) ? this->UnitMoveFailed(unit) : ERROR_UNIT_MOVE_FAILED;
		} break;
		case EVENT_UNIT_DAMAGED: {
			struct SUnitDamagedEvent* evt = (struct SUnitDamagedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_DAMAGED", UnitDamaged, evt->unit);

			CCircuitUnit* unit = GetTeamUnit(evt->unit);
			ret = (unit != nullptr)
					? this->UnitDamaged(unit, evt->attacker, evt->weaponDefId, AIFloat3(evt->dir_posF3))
					: ERROR_UNIT_DAMAGED;
		} break;
		case EVENT_UNIT_DESTROYED: {
			struct SUnitDestroyedEvent* evt = (struct SUnitDestroyedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_DESTROYED", UnitDestroyed, evt->unit);

			CEnemyInfo* attacker = GetEnemyInfo(evt->attacker);
			CCircuitUnit* unit = GetTeamUnit(evt->unit);
			if (unit != nullptr) {
				ret = this->UnitDestroyed(unit, attacker);
				UnregisterTeamUnit(unit);
			} else {
				ret = ERROR_UNIT_DESTROYED;
			}
		} break;
		case EVENT_UNIT_GIVEN: {
			struct SUnitGivenEvent* evt = (struct SUnitGivenEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_GIVEN", UnitGiven, evt->unitId);

			ret = this->UnitGiven(evt->unitId, evt->oldTeamId, evt->newTeamId);
		} break;
		case EVENT_UNIT_CAPTURED: {
			struct SUnitCapturedEvent* evt = (struct SUnitCapturedEvent*)data;
			TRACY_TOPIC_UNIT("EVENT_UNIT_CAPTURED", UnitCaptured, evt->unitId);

			ret = this->UnitCaptured(evt->unitId, evt->oldTeamId, evt->newTeamId);
		} break;
		case EVENT_ENEMY_ENTER_LOS: {
			TRACY_TOPIC("EVENT_ENEMY_ENTER_LOS", EnemyEnterLOS);

			struct SEnemyEnterLOSEvent* evt = (struct SEnemyEnterLOSEvent*)data;
			CEnemyInfo* enemy;
			bool isReal;
			std::tie(enemy, isReal) = RegisterEnemyInfo(evt->enemy, true);
			ret = isReal
					? (enemy != nullptr) ? this->EnemyEnterLOS(enemy) : ERROR_ENEMY_ENTER_LOS
					: 0;
		} break;
		case EVENT_ENEMY_LEAVE_LOS: {
			TRACY_TOPIC("EVENT_ENEMY_LEAVE_LOS", EnemyLeaveLOS);

			if (isCheating) {
				ret = 0;
			} else {
				struct SEnemyLeaveLOSEvent* evt = (struct SEnemyLeaveLOSEvent*)data;
				CEnemyInfo* enemy = GetEnemyInfo(evt->enemy);
				ret = (enemy != nullptr) ? this->EnemyLeaveLOS(enemy) : ERROR_ENEMY_LEAVE_LOS;
			}
		} break;
		case EVENT_ENEMY_ENTER_RADAR: {
			TRACY_TOPIC("EVENT_ENEMY_ENTER_RADAR", EnemyEnterRadar);

			struct SEnemyEnterRadarEvent* evt = (struct SEnemyEnterRadarEvent*)data;
			CEnemyInfo* enemy;
			bool isReal;
			std::tie(enemy, isReal) = RegisterEnemyInfo(evt->enemy, false);
			ret = isReal
					? (enemy != nullptr) ? this->EnemyEnterRadar(enemy) : ERROR_ENEMY_ENTER_RADAR
					: 0;
		} break;
		case EVENT_ENEMY_LEAVE_RADAR: {
			TRACY_TOPIC("EVENT_ENEMY_LEAVE_RADAR", EnemyLeaveRadar);

			if (isCheating) {
				ret = 0;
			} else {
				struct SEnemyLeaveRadarEvent* evt = (struct SEnemyLeaveRadarEvent*)data;
				CEnemyInfo* enemy = GetEnemyInfo(evt->enemy);
				ret = (enemy != nullptr) ? this->EnemyLeaveRadar(enemy) : ERROR_ENEMY_LEAVE_RADAR;
			}
		} break;
		case EVENT_ENEMY_DAMAGED: {
			TRACY_TOPIC("EVENT_ENEMY_DAMAGED", EnemyDamaged);

			struct SEnemyDamagedEvent* evt = (struct SEnemyDamagedEvent*)data;
			CEnemyInfo* enemy = GetEnemyInfo(evt->enemy);
			if ((enemy != nullptr) && !evt->paralyzer) {
				BarbBombDamage(this, evt->attacker, evt->damage);  // batch16p [BOMB DMG]
			}
			ret = (enemy != nullptr) ? this->EnemyDamaged(enemy) : ERROR_ENEMY_DAMAGED;
		} break;
		case EVENT_ENEMY_DESTROYED: {
			TRACY_TOPIC("EVENT_ENEMY_DESTROYED", EnemyDestroyed);

			struct SEnemyDestroyedEvent* evt = (struct SEnemyDestroyedEvent*)data;
			CEnemyInfo* enemy = GetEnemyInfo(evt->enemy);
			if (enemy != nullptr) {
				if (GetTeamUnit(evt->attacker) != nullptr) {  // batch12 [OPP LOG] we killed it
					BarbMeasureKill(this, enemy);
				}
				BarbProjectKill(this, evt->attacker, enemy);  // batch15 [PROJECT]
				BarbAirEndKill(this, evt->attacker, enemy);  // batch16
				BarbStrikeDisrupt(this, enemy);  // batch16o [DISRUPT]
				allyTeam->DyingEnemy(enemy->GetData(), lastFrame);
				ret = 0;
			} else {
				ret = ERROR_ENEMY_DESTROYED;
			}
		} break;
		case EVENT_WEAPON_FIRED: {
			TRACY_TOPIC("EVENT_WEAPON_FIRED", WeaponFired);

			ret = 0;
		} break;
		case EVENT_PLAYER_COMMAND: {
			TRACY_TOPIC("EVENT_PLAYER_COMMAND", PlayerCommand);

			struct SPlayerCommandEvent* evt = (struct SPlayerCommandEvent*)data;
			std::vector<CCircuitUnit*> units;
			units.reserve(evt->unitIds_size);
			for (int i = 0; i < evt->unitIds_size; i++) {
				units.push_back(GetTeamUnit(evt->unitIds[i]));
			}
			ret = this->PlayerCommand(units);
		} break;
		case EVENT_SEISMIC_PING: {
			TRACY_TOPIC("EVENT_SEISMIC_PING", SeismicPing);

			ret = 0;
		} break;
		case EVENT_COMMAND_FINISHED: {
			TRACY_TOPIC("EVENT_COMMAND_FINISHED", CommandFinished);

			// FIXME: commandId always == -1, no use
//			struct SCommandFinishedEvent* evt = (struct SCommandFinishedEvent*)data;
//			CCircuitUnit* unit = GetTeamUnit(evt->unitId);
//			springai::Command* command = WrappCurrentCommand::GetInstance(skirmishAIId, evt->unitId, evt->commandId);
//			this->CommandFinished(unit, evt->commandTopicId, command);
//			delete command;
			ret = 0;
		} break;
		case EVENT_LOAD: {
			TRACY_TOPIC("EVENT_LOAD", Load);

			struct SLoadEvent* evt = (struct SLoadEvent*)data;
			std::ifstream loadFileStream;
			loadFileStream.open(evt->file, std::ios::binary);
			ret = loadFileStream.is_open() ? this->Load(loadFileStream) : ERROR_LOAD;
			loadFileStream.close();
			return ret;
		} break;
		case EVENT_SAVE: {
			TRACY_TOPIC("EVENT_SAVE", Save);

			struct SSaveEvent* evt = (struct SSaveEvent*)data;
			std::ofstream saveFileStream;
			saveFileStream.open(evt->file, std::ios::binary);
			ret = saveFileStream.is_open() ? this->Save(saveFileStream) : ERROR_SAVE;
			saveFileStream.close();
			return ret;
		} break;
		case EVENT_ENEMY_CREATED: {
			TRACY_TOPIC("EVENT_ENEMY_CREATED", EnemyCreated);

			// @see Cheats::SetEventsEnabled
			// FIXME: Can't query enemy data with globalLOS
			struct SEnemyCreatedEvent* evt = (struct SEnemyCreatedEvent*)data;
			CEnemyInfo* unit;
			bool isReal;
			std::tie(unit, isReal) = RegisterEnemyInfo(evt->enemy, true);
			ret = isReal
					? (unit != nullptr) ? this->EnemyEnterLOS(unit) : EVENT_ENEMY_CREATED
					: 0;
		} break;
		case EVENT_ENEMY_FINISHED: {
			TRACY_TOPIC("EVENT_ENEMY_FINISHED", EnemyFinished);

			// @see Cheats::SetEventsEnabled
			ret = 0;
		} break;
		case EVENT_LUA_MESSAGE: {
			TRACY_TOPIC("EVENT_LUA_MESSAGE", LuaMessage);

			struct SLuaMessageEvent* evt = (struct SLuaMessageEvent*)data;
			ret = this->LuaMessage(evt->inData);
		} break;
		default: {
			LOG("%i WARNING unrecognized event: %i", skirmishAIId, topic);
			ret = 0;
		} break;
	}

#ifndef DEBUG_LOG
	ret = 0;
#endif
	return ret;
}

int CCircuitAI::HandleEndEvent(int topic, const void* data)
{
	if (topic == EVENT_RELEASE) {
		TRACY_TOPIC("EVENT_RELEASE::END", ReleaseEnd);

		struct SReleaseEvent* evt = (struct SReleaseEvent*)data;
		return this->Release(evt->reason);
	}
	return 0;
}

int CCircuitAI::HandleResignEvent(int topic, const void* data)
{
	switch (topic) {
		case EVENT_RELEASE: {
			TRACY_TOPIC("EVENT_RELEASE::RESIGN", ReleaseResign);

			struct SReleaseEvent* evt = (struct SReleaseEvent*)data;
			return this->Release(evt->reason);
		} break;
		case EVENT_UPDATE: {
			FrameMarkNamed(CProfiler::GetInstance().GetEventUpdateName(skirmishAIId));
			TRACY_TOPIC("EVENT_UPDATE::RESIGN", UpdateResign);

			struct SUpdateEvent* evt = (struct SUpdateEvent*)data;
			if (evt->frame % (TEAM_SLOWUPDATE_RATE * INCOME_SAMPLES) == 0) {
				const int mId = metalRes->GetResourceId();
				const int eId = energyRes->GetResourceId();
				float m = game->GetTeamResourceStorage(ownerTeamId, mId) - HIDDEN_STORAGE - game->GetTeamResourceCurrent(ownerTeamId, mId);
				float e = game->GetTeamResourceStorage(ownerTeamId, eId) - HIDDEN_STORAGE - game->GetTeamResourceCurrent(ownerTeamId, eId);
				m = std::min(economy->GetCurrent(metalRes), std::max(0.f, 0.8f * m));
				e = std::min(economy->GetCurrent(energyRes), std::max(0.f, 0.2f * e));
				economy->SendResource(metalRes, m, ownerTeamId);
				economy->SendResource(energyRes, e, ownerTeamId);
			}
		} break;
		default: break;
	}
	return 0;
}

std::string CCircuitAI::ValidateMod()
{
	const int minEngineVer = 105;
	const char* engineVersion = engine->GetVersionMajor();
	int ver = atoi(engineVersion);
	if (ver < minEngineVer) {
		LOG("Engine must be %i or higher! (Current: %s)", minEngineVer, engineVersion);
		return "";
	}

	Mod* mod = callback->GetMod();
	const char* name = mod->GetShortName();
	delete mod;
	if (name == nullptr) {
		LOG("Can't get name of the game. Aborting!");  // NOTE: Sign of messed up spring/AI installation
		return "";
	}

	return name;
}

void CCircuitAI::CheatPreload()
{
	auto& enemies = callback->GetEnemyUnits();
	for (Unit* e : enemies) {
		CEnemyInfo* enemy = RegisterEnemyInfo(e);
		if (enemy != nullptr) {
			this->EnemyEnterLOS(enemy);
		}
	}
}

int CCircuitAI::Init(int skirmishAIId, const struct SSkirmishAICallback* sAICallback)
{
	LOG(version);
	this->skirmishAIId = skirmishAIId;
	callback->Init(sAICallback);
	engine = std::unique_ptr<CEngine>(new CEngine(sAICallback, skirmishAIId));
	map = std::unique_ptr<CMap>(new CMap(sAICallback, callback->GetMap()));
	drawer = std::unique_ptr<Drawer>(map->GetDrawer());
	unitAPI = std::unique_ptr<CUnitAPI>(new CUnitAPI(sAICallback, skirmishAIId));
	const std::string modName = ValidateMod();
	if (modName.empty()) {
		return ERROR_INIT;
	}

#ifdef DEBUG_VIS
	debugDrawer = std::unique_ptr<CDebugDrawer>(new CDebugDrawer(this, sAICallback));
	if (debugDrawer->Init() != 0) {
		return ERROR_INIT;
	}
#endif

	CreateGameAttribute();
	scheduler = std::make_shared<CScheduler>();
	scheduler->Init(scheduler);

	InitRoles();  // core c++ implemented roles
	const std::string profile = InitOptions();  // Inits GameAttribute
	scriptManager = std::make_shared<CScriptManager>(this);
	setupManager = std::make_shared<CSetupManager>(this, &gameAttribute->GetSetupData());
	script = new CInitScript(GetScriptManager(), this);
	script->RegisterCore();  // partially registers CSetupManager
	std::vector<std::string> cfgParts;
	CCircuitDef::SArmorInfo armor;
	if (!script->InitConfig(profile, cfgParts, armor)) {
		Release(RELEASE_SCRIPT);
		return ERROR_INIT;
	}

	if (!InitSide()) {
		Release(RELEASE_SIDE);
		return ERROR_INIT;
	}

	InitWeaponDefs();
	float decloakRadius;
	InitUnitDefs(armor, decloakRadius);  // Inits TerrainData

	setupManager->DisabledUnits();
	if (!setupManager->OpenConfig(profile, cfgParts)) {
		Release(RELEASE_CONFIG);
		return ERROR_INIT;
	}
	setupManager->ReadConfig();
//	if (!setupManager->PickCommander()) {
//		Release(RELEASE_COMMANDER);
//		return ERROR_INIT;
//	}

	allyTeam = setupManager->GetAllyTeam();
	// TODO: isAllyTeamInit is a workaround: when config has issues and exception is thrown between
	// allyTeam assignment and allyTeam->Init() call then allyTeam->Release() is invoked.
	// Assignment and Init() should be simultaneous, but it has dependency on data from
	// terrainManager and economyManager and vice versa. Instead terrainManager and economyManager could
	// receive temporary structs with required info (seems only team size required).
	isAllyTeamInit = false;
	isAllyAware &= allyTeam->GetSize() > 1;

	terrainManager = std::make_shared<CTerrainManager>(this, &gameAttribute->GetTerrainData());
	terrainManager->InitAnalyzer();
	economyManager = std::make_shared<CEconomyManager>(this);
	// NOTE: ReadConfig() on bad json throws exception and leaks allocations in between.
	// Hence user input processing must never be inside class constructor.
	economyManager->InitHandlers();
	economy = callback->GetEconomy();

	isAllyTeamInit = true;
	allyTeam->Init(this, decloakRadius);
	mapManager = allyTeam->GetMapManager();
	enemyManager = allyTeam->GetEnemyManager();
	metalManager = allyTeam->GetMetalManager();
	energyManager = allyTeam->GetEnergyManager();
	pathfinder = allyTeam->GetPathfinder();

	// FIXME: CanChooseStartPos = false, finish start factory and position selection
//	if (setupManager->HasStartBoxes() && setupManager->CanChooseStartPos()) {
//		const CSetupManager::StartPosType spt = metalManager->HasMetalSpots() ?
//												CSetupManager::StartPosType::METAL_SPOT :
//												CSetupManager::StartPosType::RANDOM;
//		setupManager->PickStartPos(spt);
//	}

	factoryManager = std::make_shared<CFactoryManager>(this);
	factoryManager->InitHandlers();
	builderManager = std::make_shared<CBuilderManager>(this);
	builderManager->InitHandlers();
	militaryManager = std::make_shared<CMilitaryManager>(this);
	militaryManager->InitHandlers();

	// TODO: Remove EconomyManager from module (move abilities to BuilderManager).
	modules.push_back(militaryManager);
	modules.push_back(builderManager);
	modules.push_back(factoryManager);  // NOTE: Contains special last-module unit handlers.
	modules.push_back(economyManager);  // NOTE: Uses unit's manager != nullptr, thus must be last.

	terrainManager->Init();
	economyManager->InitEconomyScores();

	script->RegisterMgr();
	if (!script->Init()) {
		Release(RELEASE_SCRIPT);
		return ERROR_INIT;
	}

	// Delay threat ranges initialization from allyTeam->Init()
	// so cdef.SetRange() in AiMain() could make an effect.
	allyTeam->InitThreatRanges(this);

	for (auto& module : modules) {
		if (!module->InitScript()) {
			Release(RELEASE_SCRIPT);
			return ERROR_INIT;
		}
	}

	if (isCheating) {
		cheats->SetEnabled(true);
		cheats->SetEventsEnabled(true);
		scheduler->RunJobAt(CScheduler::GameJob(&CCircuitAI::CheatPreload, this), skirmishAIId + 1);
	}

	if (isCommMerge) {
		if ((GetEnemyTeamSize() < allyTeam->GetAliveSize() / 2.f)/* || (allyTeam->GetAliveSize() > 4)*/) {
			mergeTask = CScheduler::GameJob([this] {
#if 1
				if (allyTeam->GetLeaderId() == teamId) {
					scheduler->RemoveJob(mergeTask);
				} else if (factoryManager->GetFactoryCount() > 0) {
					MobileSlave(allyTeam->GetLeaderId());
					scheduler->RemoveJob(mergeTask);
				}
#else
				// Complete resign by area
				if (allyTeam->GetLeaderId() == teamId) {
					scheduler->RemoveJob(mergeTask);
				} else if (factoryManager->GetFactoryCount() > 0) {
					CCircuitUnit* commander = setupManager->GetCommander();
					if (commander == nullptr) {
						commander = teamUnits.begin()->second;
					}
					int ownerId = allyTeam->GetAreaTeam(commander->GetArea()).teamId;
					if ((ownerId != teamId) && (ownerId >= 0)) {
						Resign(ownerId);
					}
				}
#endif
			});
			scheduler->RunJobEvery(mergeTask, FRAMES_PER_SEC, FRAMES_PER_SEC * 10);
#if 0
		} else if (allyTeam->GetAliveSize() > 2) {
			// FIXME: Follower AI shares all its mobile non-builder-role units to Leader AI.
			// Results in constantly building scouts or anti-air due to highest importance in response
			// and having them always 0 due to sharing.
			mergeTask = CScheduler::GameJob([this] {
				if (allyTeam->GetLeaderId() == teamId) {
					scheduler->RemoveJob(mergeTask);
				} else if (factoryManager->GetNoT1FacCount() > 0) {
					MobileSlave(allyTeam->GetLeaderId());
					scheduler->RemoveJob(mergeTask);
				}
			});
			scheduler->RunJobEvery(mergeTask, FRAMES_PER_SEC, FRAMES_PER_SEC * 10);
#endif
		}
	}

	scheduler->ProcessInit();  // Init modules: allows to manipulate units on gadget:Initialize
	setupManager->Welcome();

	setupManager->CloseConfig();
	isInitialized = true;

	return 0;  // signaling: OK
}

int CCircuitAI::Release(int reason)
{
	{  // batch17h [GAME END] one line per AI: result and whole-game bomber totals
		static std::set<int> logged;
		if (logged.insert(GetSkirmishAIId()).second) {
			const SBarbTot& bt = barbTot[GetSkirmishAIId()];
			const char* ta = getenv("BARB_THROTTLE_AI");
			const int thr = ((ta != nullptr) && (atoi(ta) == GetSkirmishAIId())) ? 1 : 0;
			float val = 0.f, valS = 0.f;  // batch17i: metal value left (all / buildings)
			for (const auto& kv : GetTeamUnits()) {
				const float m = kv.second->GetCircuitDef()->GetCostM();
				val += m;
				if (!kv.second->GetCircuitDef()->IsMobile()) {
					valS += m;
				}
			}
			const char* wa = getenv("BARB_AIRWALL_AI");  // batch17k
			const int wl = ((wa != nullptr) && (atoi(wa) == GetSkirmishAIId())) ? 1 : 0;
			LOG("[GAME END] ai=%d t=%d:%02d reason=%d units=%d throttled=%d sorties=%d eco=%.0f lost=%.0f value=%.0f static=%.0f wall=%d", GetSkirmishAIId(), GetLastFrame() / 1800, GetLastFrame() % 1800 / 30,
					reason, (int)GetTeamUnits().size(), thr, bt.n, bt.eco, bt.lost, val, valS, wl);
		}
	}
	delete economy, delete metalRes, delete energyRes;
	economy = nullptr;
	metalRes = energyRes = nullptr;

	if (!isInitialized && (reason < RELEASE_SIDE)) {
		return 0;
	}

	scheduler->ProcessRelease();
	scheduler = nullptr;

	delete script;  // NOTE: Threaded scripts, hence destroy contexts after scheduler
	script = nullptr;

	if (reason == RELEASE_RESIGN) {
		factoryManager->Release();
		builderManager->Release();
		militaryManager->Release();
	}

	if (reason == 1) {  // @see SReleaseEvent
		gameAttribute->SetGameEnd(true);
	}
	if (terrainManager != nullptr) {
		terrainManager->OnAreaUsersUpdated();
	}

	weaponDefs.clear();
	defsById.clear();
	defsByName.clear();

	modules.clear();
	militaryManager = nullptr;
	economyManager = nullptr;
	factoryManager = nullptr;
	builderManager = nullptr;
	terrainManager = nullptr;
	metalManager = nullptr;
	energyManager = nullptr;
	pathfinder = nullptr;
	setupManager = nullptr;
	enemyManager = nullptr;
	mapManager = nullptr;
	scriptManager = nullptr;

	for (CCircuitUnit* unit : actionUnits) {
		if (unit->IsDead()) {  // instance is not in teamUnits
			delete unit;
		}
	}
	actionUnits.clear();
	for (auto& kv : teamUnits) {
		delete kv.second;
	}
	teamUnits.clear();
	garbage.clear();
	for (auto& kv : enemyInfos) {
		delete kv.second;
	}
	enemyInfos.clear();
	if (allyTeam != nullptr && isAllyTeamInit) {
		allyTeam->Release();
		allyTeam = nullptr;
//		isAllyTeamInit = false;
	}

	DestroyGameAttribute();

#ifdef DEBUG_VIS
	debugDrawer = nullptr;
#endif

	isInitialized = false;

	return 0;  // signaling: OK
}

int CCircuitAI::Update(int frame)
{
	destroyed.clear();
	lastFrame = frame;
	BarbMeasureTick(this, frame);  // batch12 [LEAK END] [CONF LOG] [OPP LOG]
	BarbScenarioTick(this, frame);  // batch17z [SCENARIO] [POS] test harness
	static bool barbDefsLogged = false;  // [DEFS LOG] exact unit id -> name list once per game - REMOVE BEFORE UPSTREAM
	if (!barbDefsLogged && (frame > 0)) {
		barbDefsLogged = true;
		std::string line;
		int n = 0;
		for (CCircuitDef& cdef : defsById) {
			if (cdef.GetDef() == nullptr) {
				continue;
			}
			line += " " + std::to_string(cdef.GetId()) + "=" + cdef.GetDef()->GetName();
			if (++n % 40 == 0) {
				LOG("[DEFS LOG]%s", line.c_str());
				line.clear();
			}
		}
		if (!line.empty()) {
			LOG("[DEFS LOG]%s", line.c_str());
		}
	}
	if ((frame > 0) && (frame % (FRAMES_PER_SEC * 60) == 0) && (economyManager != nullptr)) {  // [ECO LOG] test-only - REMOVE BEFORE UPSTREAM
		LOG("[ECO LOG] ai=%d min=%d income=%.1f cur=%.0f store=%.0f pull=%.1f factories=%d army=%.0f", skirmishAIId,
				frame / (FRAMES_PER_SEC * 60), economyManager->GetAvgMetalIncome(), economyManager->GetMetalCur(),
				economyManager->GetMetalStore(), economyManager->GetMetalPull(), factoryManager->GetFactoryCount(),
				militaryManager->GetArmyCost());
		LOG("[ECO2 LOG] ai=%d min=%d eIncome=%.0f eCur=%.0f eStore=%.0f eFull=%d mFull=%d convTasks=%d rezTasks=%d reclTasks=%d workers=%d guards=%d",
				skirmishAIId, frame / (FRAMES_PER_SEC * 60), economyManager->GetAvgEnergyIncome(), economyManager->GetEnergyCur(),
				economyManager->GetEnergyStore(), (int)economyManager->IsEnergyFull(), (int)economyManager->IsMetalFull(),
				(int)builderManager->GetTasks(IBuilderTask::BuildType::CONVERT).size(),
				(int)builderManager->GetTasks(IBuilderTask::BuildType::RESURRECT).size(),
				(int)builderManager->GetTasks(IBuilderTask::BuildType::RECLAIM).size(),
				(int)builderManager->GetWorkerCount(), (int)militaryManager->GetGuardTaskNum());  // [ECO2 LOG] test-only
		int nanos = 0;  // [BP LOG] test-only - REMOVE BEFORE UPSTREAM
		for (auto& kv : teamUnits) {
			if (kv.second->GetCircuitDef()->IsAssist()) {
				++nanos;
			}
		}
		LOG("[BP LOG] ai=%d min=%d nanos=%d mobileBP=%.0f", skirmishAIId, frame / (FRAMES_PER_SEC * 60), nanos,
				builderManager->GetBuildPower());
	}
	
	if ((frame > 0) && (economyManager != nullptr) && BarbBoOn(skirmishAIId)) {  // batch18a [BOE] build-order drill
		springai::Resource* metalRes = economyManager->GetMetalRes();  // batch18a3: the members are null until resign
		springai::Resource* energyRes = economyManager->GetEnergyRes();
		if ((frame % (FRAMES_PER_SEC * 30) == 0) && (metalManager != nullptr) && (setupManager != nullptr)) {  // batch18b
			char tb30[16];
			BarbBoTime(frame, tb30, sizeof(tb30));
			const AIFloat3 home = setupManager->GetBasePos();
			const CMetalData::Metals& spots = metalManager->GetSpots();
			std::vector<char> ours(spots.size(), 0);
			for (auto& kv : teamUnits) {
				if (kv.second->GetCircuitDef()->IsMex() && !kv.second->GetUnit()->IsBeingBuilt()) {
					const int i = metalManager->FindNearestSpot(kv.second->GetPos(frame));
					if ((i >= 0) && ((size_t)i < spots.size())) {
						ours[i] = 1;
					}
				}
			}
			int cnt[3][3] = {};  // ring x {ours, open, taken}
			for (size_t i = 0; i < spots.size(); ++i) {
				const float d = spots[i].position.distance2D(home);
				const int r = (d < 1500.f) ? 0 : ((d < 2500.f) ? 1 : 2);
				const int st = ours[i] ? 0 : (metalManager->IsOpenSpot((int)i) ? 1 : 2);
				++cnt[r][st];
			}
			LOG("[BOS] ai=%d t=%s f=%d home=%d/%d/%d near=%d/%d/%d far=%d/%d/%d",
					skirmishAIId, tb30, frame, cnt[0][0], cnt[0][1], cnt[0][2], cnt[1][0], cnt[1][1], cnt[1][2], cnt[2][0], cnt[2][1], cnt[2][2]);
			std::map<std::string, int> jobs;
			for (auto& kv : teamUnits) {
				CCircuitUnit* u = kv.second;
				CCircuitDef* cd = u->GetCircuitDef();
				if (!cd->IsMobile() || !cd->IsBuilder() || u->GetUnit()->IsBeingBuilt()) {
					continue;
				}
				IUnitTask* t = u->GetTask();
				std::string j;
				if (t == nullptr) {
					j = "none";
				} else if (t->GetType() == IUnitTask::Type::BUILDER) {
					IBuilderTask* bt = static_cast<IBuilderTask*>(t);
					const float d = bt->GetTaskPos().distance2D(home);
					j = std::string(BarbBoBuildName(bt->GetBuildType())) + ((d < 1500.f) ? "@h" : ((d < 2500.f) ? "@n" : "@f"));
				} else {
					switch (t->GetType()) {
						case IUnitTask::Type::IDLE:    j = "idle"; break;
						case IUnitTask::Type::WAIT:    j = "wait"; break;
						case IUnitTask::Type::RETREAT: j = "retreat"; break;
						case IUnitTask::Type::PLAYER:  j = "player"; break;
						case IUnitTask::Type::FIGHTER: j = "fight"; break;
						default:                       j = "other"; break;
					}
				}
				if (cd->IsRoleComm()) {
					j = "C:" + j;
				}
				++jobs[j];
			}
			std::string js;
			for (auto& jkv : jobs) {
				js += " " + jkv.first + "=" + std::to_string(jkv.second);
			}
			LOG("[BOC] ai=%d t=%s f=%d%s", skirmishAIId, tb30, frame, js.c_str());
			LOG("[BOX] ai=%d t=%s f=%d %s", skirmishAIId, tb30, frame, BarbBoMexStats(skirmishAIId).c_str());
			LOG("[BOP] ai=%d t=%s f=%d mexTasks=%d%s", skirmishAIId, tb30, frame,
					(int)builderManager->GetTasks(IBuilderTask::BuildType::MEX).size(), BarbBoPickStats(skirmishAIId).c_str());  // batch18c
		}
		static std::map<int, float> barbBoWasteM, barbBoWasteE;  // ai -> cumulative overflow
		if (frame % FRAMES_PER_SEC == 0) {
			
			// batch18a2: Economy::GetExcess crashes on this engine - storage full -> income not used this second is lost
			if (economy->GetCurrent(metalRes) >= 0.99f * economy->GetStorage(metalRes)) {
				barbBoWasteM[skirmishAIId] += std::max(0.f, economy->GetIncome(metalRes) - economy->GetUsage(metalRes));
			}
			if (economy->GetCurrent(energyRes) >= 0.99f * economy->GetStorage(energyRes)) {
				barbBoWasteE[skirmishAIId] += std::max(0.f, economy->GetIncome(energyRes) - economy->GetUsage(energyRes));
			}
		}
		if (frame % (FRAMES_PER_SEC * 5) == 0) {
			int bIdle = 0, bBusy = 0, fIdle = 0, fBusy = 0, nanos = 0;
			float bpIdle = 0.f, bpBusy = 0.f;
			for (auto& kv : teamUnits) {
				CCircuitUnit* u = kv.second;
				CCircuitDef* cd = u->GetCircuitDef();
				if (!cd->IsBuilder() || u->GetUnit()->IsBeingBuilt()) {
					continue;
				}
				IUnitTask* t = u->GetTask();
				const IUnitTask::Type tt = (t != nullptr) ? t->GetType() : IUnitTask::Type::NIL;
				const bool idleTask = (tt == IUnitTask::Type::NIL) || (tt == IUnitTask::Type::IDLE) || (tt == IUnitTask::Type::WAIT);
				if (cd->IsMobile()) {
					if (idleTask) {
						++bIdle;
						bpIdle += cd->GetBuildSpeed();
					} else {
						++bBusy;
						bpBusy += cd->GetBuildSpeed();
					}
				} else if (factoryManager->GetFactoryDef(cd) != nullptr) {
					auto cmds = u->GetUnit()->GetCurrentCommands();
					((idleTask || cmds.empty()) ? fIdle : fBusy)++;
					utils::free_clear(cmds);
				} else if (cd->IsAssist()) {
					++nanos;
				}
			}
			char tb[16];
			BarbBoTime(frame, tb, sizeof(tb));
			LOG("[BOE] ai=%d t=%s f=%d mInc=%.1f mUse=%.1f mPull=%.1f mCur=%.0f mSto=%.0f mWaste=%.0f eInc=%.0f eUse=%.0f ePull=%.0f eCur=%.0f eSto=%.0f eWaste=%.0f bIdle=%d bBusy=%d bpIdle=%.0f bpBusy=%.0f fIdle=%d fBusy=%d nanos=%d army=%.0f",
					skirmishAIId, tb, frame, economy->GetIncome(metalRes), economy->GetUsage(metalRes), economy->GetPull(metalRes),
					economy->GetCurrent(metalRes), economy->GetStorage(metalRes), barbBoWasteM[skirmishAIId],
					economy->GetIncome(energyRes), economy->GetUsage(energyRes), economy->GetPull(energyRes),
					economy->GetCurrent(energyRes), economy->GetStorage(energyRes), barbBoWasteE[skirmishAIId],
					bIdle, bBusy, bpIdle, bpBusy, fIdle, fBusy, nanos, militaryManager->GetArmyCost());
		}
	}
	if (isResigned) {
		Release(RELEASE_RESIGN);
		NotifyResign();
		return 0;
	}

	if (!garbage.empty()) {
		CCircuitUnit* unit = *garbage.begin();
		UnitDestroyed(unit, nullptr);
		UnregisterTeamUnit(unit);
		garbage.erase(unit);  // NOTE: UnregisterTeamUnit may erase unit
	}

	for (const CEnemyUnit* data : allyTeam->GetDyingEnemies()) {
		CEnemyInfo* enemy = GetEnemyInfo(data->GetId());
		if (enemy != nullptr) {  // EnemyDestroyed right after UpdateEnemyDatas but before this Update
			EnemyDestroyed(enemy);
			UnregisterEnemyInfo(enemy);
		}
	}

	allyTeam->Update(this);

	scheduler->ProcessJobs(frame);
	if (frame % TEAM_SLOWUPDATE_RATE == skirmishAIId) {
		// NOTE: Probably should be last in ProcessJobs queue, after all income updates if it was in the same frame.
		//       Hence it is not:
		// scheduler->RunJobEvery(CScheduler::GameJob(&CInitScript::Update, script), TEAM_SLOWUPDATE_RATE, skirmishAIId);
		script->Update();
	}
	UpdateActions();

#ifdef DEBUG_VIS
	if (frame % FRAMES_PER_SEC == 0) {
		allyTeam->GetEnergyGrid()->UpdateVis();
		debugDrawer->Refresh();
	}
#endif

	return 0;  // signaling: OK
}

int CCircuitAI::Message(int playerId, const char* message)
{
#ifdef DEBUG_VIS
	const char cmdBreak[]   = "~break";
	const char cmdReload[]  = "~reload";

	const char cmdPos[]     = "~стройсь\0";
	const char cmdSelfD[]   = "~Згинь, нечистая сила!\0";

	const char cmdBlock[]   = "~block";
	const char cmdWBlock[]  = "~wbdraw";  // widget block draw

	const char cmdArea[]    = "~area";
	const char cmdPath[]    = "~path";
	const char cmdKnn[]     = "~knn";
	const char cmdLog[]     = "~log";
	const char cmdBTask[]   = "~btask";
	const char cmdChoke[]   = "~choke";
	const char cmdMetal[]   = "~metal";
	const char cmdMouse[]   = "~mouse";

	const char cmdThreat[]  = "~threat";
	const char cmdWTDraw[]  = "~wtdraw";  // widget threat draw
	const char cmdWTDiv[]   = "~wtdiv";
	const char cmdWTPrint[] = "~wtprint";

	const char cmdInfl[]    = "~infl";
	const char cmdWIDraw[]  = "~widraw";  // widget influence draw
	const char cmdWIDiv[]   = "~widiv";
	const char cmdWIPrint[] = "~wiprint";

	const char cmdGrid[]    = "~grid";
	const char cmdNode[]    = "~node";
	const char cmdLink[]    = "~link";

	const char cmdName[]    = "~name";
	const char cmdEnd[]     = "~end";

	if (message[0] != '~') {
		return 0;
	}

	auto selfD = [this]() {
		auto units = callback->GetTeamUnits();
		for (Unit* u : units) {
			u->SelfDestruct();
			delete u;
		}
	};

	size_t msgLength = strlen(message);

	if (strncmp(message, cmdBreak, 6) == 0) {
		__asm__("int3");
	}
	else if (strncmp(message, cmdReload, 7) == 0) {
		game->SetPause(true, "reload");
		scriptManager->Reload();
	}

	else if ((msgLength == strlen(cmdPos)) && (strcmp(message, cmdPos) == 0)) {
		setupManager->PickStartPos(CSetupManager::StartPosType::RANDOM);
	}
	else if ((msgLength == strlen(cmdSelfD)) && (strcmp(message, cmdSelfD) == 0)) {
		selfD();
	}

	else if (strncmp(message, cmdBlock, 6) == 0) {
		terrainManager->ToggleVis();
	}
	else if (strncmp(message, cmdWBlock, 7) == 0) {
		if (teamId == atoi((const char*)&message[8])) {
			terrainManager->ToggleWidgetDraw();
		}
	}

	else if (strncmp(message, cmdArea, 5) == 0) {
		gameAttribute->GetTerrainData().ToggleVis(lastFrame);
	}
	else if (strncmp(message, cmdPath, 5) == 0) {
		pathfinder->ToggleVis(this);
	}
	else if (strncmp(message, cmdKnn, 4) == 0) {
		const AIFloat3 dbgPos = map->GetMousePos();
		int index = metalManager->FindNearestCluster(dbgPos);
		drawer->AddPoint(metalManager->GetClusters()[index].position, "knn");
	}
	else if (strncmp(message, cmdLog, 4) == 0) {
		auto selection = callback->GetSelectedUnits();
		for (Unit* u : selection) {
			CCircuitUnit* unit = GetTeamUnit(u->GetUnitId());
			if (unit != nullptr) {
				unit->Log();
			}
		}
		utils::free_clear(selection);
	}
	else if (strncmp(message, cmdBTask, 6) == 0) {
		if (teamId == atoi((const char*)&message[7])) {
			builderManager->Log();
		}
	}
	else if (strncmp(message, cmdChoke, 6) == 0) {
		gameAttribute->GetTerrainData().ToggleTAVis(lastFrame);
	}
	else if (strncmp(message, cmdMetal, 6) == 0) {
		gameAttribute->GetMetalData().ToggleTAVis(lastFrame);
	}
	else if (strncmp(message, cmdMouse, 6) == 0) {
		AIFloat3 mousePos = map->GetMousePos();
		LOG("%f, %f, %f", mousePos.x, mousePos.y, mousePos.z);
		auto selection = callback->GetSelectedUnits();
		if (!selection.empty()) {
			for (Unit* u : selection) {
				CCircuitUnit* unit = GetTeamUnit(u->GetUnitId());
				if (unit != nullptr) {
					terrainManager->LogTerrainAt(unit->GetCircuitDef(), mousePos);
				}
			}
			utils::free_clear(selection);
		}
	}

	else if (strncmp(message, cmdThreat, 7) == 0) {
		mapManager->GetThreatMap()->ToggleSDLVis();
	}
	else if (strncmp(message, cmdWTDraw, 7) == 0) {
		if (teamId == atoi((const char*)&message[8])) {
			mapManager->GetThreatMap()->ToggleWidgetDraw();
		}
	}
	else if (strncmp(message, cmdWTDiv, 6) == 0) {
		std::string s(message);
		auto start = s.rfind(" ");
		std::string layer = (start != std::string::npos) ? s.substr(start + 1) : "";
		mapManager->GetThreatMap()->SetMaxThreat(atof((const char*)&message[7]), layer);
	}
	else if (strncmp(message, cmdWTPrint, 8) == 0) {
		if (teamId == atoi((const char*)&message[9])) {
			mapManager->GetThreatMap()->ToggleWidgetPrint();
		}
	}

	else if (strncmp(message, cmdInfl, 5) == 0) {
		mapManager->GetInflMap()->ToggleSDLVis();
	}
	else if (strncmp(message, cmdWIDraw, 7) == 0) {
		if (teamId == atoi((const char*)&message[8])) {
			mapManager->GetInflMap()->ToggleWidgetDraw();
		}
	}
	else if (strncmp(message, cmdWIDiv, 6) == 0) {
		mapManager->GetInflMap()->SetMaxThreat(atof((const char*)&message[7]));
	}
	else if (strncmp(message, cmdWIPrint, 8) == 0) {
		if (teamId == atoi((const char*)&message[9])) {
			mapManager->GetInflMap()->ToggleWidgetPrint();
		}
	}

	else if (strncmp(message, cmdGrid, 5) == 0) {
		auto selection = callback->GetSelectedUnits();
		if (!selection.empty()) {
			if (selection[0]->GetAllyTeam() == allyTeamId) {
				allyTeam->GetEnergyGrid()->ToggleVis();
			}
			utils::free_clear(selection);
		} else if (allyTeam->GetEnergyGrid()->IsVis()) {
			allyTeam->GetEnergyGrid()->ToggleVis();
		}
	}
	else if (strncmp(message, cmdNode, 5) == 0) {
		const AIFloat3 dbgPos = map->GetMousePos();
		economyManager->GetEnergyGrid()->DrawNodePylons(dbgPos);
	}
	else if (strncmp(message, cmdLink, 5) == 0) {
		const AIFloat3 dbgPos = map->GetMousePos();
		economyManager->GetEnergyGrid()->DrawLinkPylons(dbgPos);
	}

	else if (strncmp(message, cmdName, 5) == 0) {
		pathfinder->SetDbgDef(GetCircuitDef(message[6]));
		pathfinder->SetDbgPos(map->GetMousePos());
		const AIFloat3& dbgPos = pathfinder->GetDbgPos();
		LOG("%f, %f, %f, %i", dbgPos.x, dbgPos.y, dbgPos.z, pathfinder->GetDbgDef());
	}
	else if (strncmp(message, cmdEnd, 4) == 0) {
		pathfinder->SetDbgType(atoi((const char*)&message[5]));
		AIFloat3 endPos = map->GetMousePos();
		std::shared_ptr<IPathQuery> query = pathfinder->CreateDbgPathQuery(GetThreatMap(),
				endPos, pathfinder->GetSquareSize());
		if (query != nullptr) {
			pathfinder->SetDbgQuery(query);
			pathfinder->RunQuery(scheduler.get(), query);
		}
		LOG("%f, %f, %f, %i", endPos.x, endPos.y, endPos.z, pathfinder->GetDbgType());
	}
#endif

	return 0;  // signaling: OK
}

int CCircuitAI::UnitCreated(CCircuitUnit* unit, CCircuitUnit* builder)
{
	
	if (BarbBoOn(skirmishAIId) && (economyManager != nullptr)) {  // batch18a [BO] build-order drill; batch18a3 guard
		char tb[16];
		BarbBoTime(lastFrame, tb, sizeof(tb));
		CCircuitDef* cd = unit->GetCircuitDef();
		LOG("[BO] ai=%d t=%s f=%d START %s cat=%c id=%d cost=%.0f by=%s d=%.0f", skirmishAIId, tb, lastFrame, cd->GetDef()->GetName(),
				BarbBoCat(this, cd, economyManager->GetMetalRes(), economyManager->GetEnergyRes()), unit->GetId(), cd->GetCostM(),
				(builder != nullptr) ? builder->GetCircuitDef()->GetDef()->GetName() : "-",
				unit->GetPos(lastFrame).distance2D(setupManager->GetBasePos()));  // batch18b d=
	}
	for (auto& module : modules) {
		module->UnitCreated(unit, builder);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::UnitFinished(CCircuitUnit* unit)
{
	if (unit->GetUnit()->IsBeingBuilt() || (unit->GetTask() == nullptr)) {
		// NOTE: unit->GetTask()=nullptr in case of UnitCreated=>UnitDestroyed=>UnitFinished sequence
		// and unit->GetUnit()->IsBeingBuilt() when spawned full health by gadget UnitFinished=>UnitCreated
		return 0;
	}
	unit->SetIsFinished();  // TODO: Investigate rezz, plop and capture
	
	if (BarbBoOn(skirmishAIId) && (economyManager != nullptr)) {  // batch18a [BO] build-order drill; batch18a3 guard
		char tb[16];
		BarbBoTime(lastFrame, tb, sizeof(tb));
		CCircuitDef* cd = unit->GetCircuitDef();
		LOG("[BO] ai=%d t=%s f=%d DONE %s cat=%c id=%d cost=%.0f", skirmishAIId, tb, lastFrame, cd->GetDef()->GetName(),
				BarbBoCat(this, cd, economyManager->GetMetalRes(), economyManager->GetEnergyRes()), unit->GetId(), cd->GetCostM());
	}
	if (unit->GetCircuitDef()->IsMobile() && unit->GetCircuitDef()->IsAttacker() && !unit->GetCircuitDef()->IsRoleBuilder()
		&& !unit->GetCircuitDef()->IsRoleComm())  // [BUILD LOG] test-only - REMOVE BEFORE UPSTREAM
	{
		fprintf(stderr, "[BUILD LOG] ai=%d frame=%d unit=%s\n", skirmishAIId, lastFrame, unit->GetCircuitDef()->GetDef()->GetName());
	}
	if (!unit->GetCircuitDef()->IsMobile() && (factoryManager->GetFactoryDef(unit->GetCircuitDef()) != nullptr)) {  // [FAC LOG] test-only - REMOVE BEFORE UPSTREAM
		LOG("[FAC LOG] ai=%d time=%d:%02d frame=%d fac=%s factories=%d", skirmishAIId, lastFrame / (FRAMES_PER_SEC * 60),
				(lastFrame / FRAMES_PER_SEC) % 60, lastFrame, unit->GetCircuitDef()->GetDef()->GetName(), factoryManager->GetFactoryCount());
	}
	if (unit->GetCircuitDef()->GetMainRole() == ROLE_TYPE(SCOUT)) {  // [SCOUT BUILT] test-only - REMOVE BEFORE UPSTREAM
		fprintf(stderr, "[SCOUT BUILT] ai=%d frame=%d unit=%s\n", skirmishAIId, lastFrame, unit->GetCircuitDef()->GetDef()->GetName());
	}

	// NOTE: "response" structure and limits are per AI
	if (isSlave
		&& unit->GetCircuitDef()->IsMobile()
		&& !unit->GetCircuitDef()->IsRoleBuilder())
	{
		economy->SendUnits({unit->GetUnit()}, allyTeam->GetLeaderId());
		if (unit->GetTask() != nullptr) {  // NOTE: Won't send nanoframes but UnregisterTeamUnit may be already called.
			UnitDestroyed(unit, nullptr);
		}
		// BAR on SendUnits invokes EVENT_UNIT_CAPTURED, no need for:
		UnregisterTeamUnit(unit);
		return 0;
	}

	// FIXME: Random-Side workaround
	// Faction data used before UnitFinished reaches EconomyManager where it sets side if commander is null.
	// Option: remove faction specific lists and make common by economy type list with all water/underwater/factions units.
	// Cons: iterating over full list.
	if (unit->GetCircuitDef()->IsRoleComm() && (setupManager->GetCommander() == nullptr)) {
		setupManager->SetCommander(unit);
	}

	unit->GetCircuitDef()->AdjustSinceFrame(lastFrame);
	TRY_UNIT(this, unit,
		unit->CmdFireAtRadar(true);
		unit->GetUnit()->SetAutoRepairLevel(0);
		unit->GetUnit()->SetOn(unit->GetCircuitDef()->IsOn());
		if (unit->GetCircuitDef()->IsAbleToCloak()
			&& unit->GetCircuitDef()->GetCloakCost() < economyManager->GetAvgEnergyIncome() * 0.1f)
		{
			unit->CmdCloak(true);
		}
	)

	for (auto& module : modules) {
		module->UnitFinished(unit);
	}

	if (!unit->IsDead()  // AiUnitAdded script can give away unit by now
		&& (unit->GetTask()->GetType() != IUnitTask::Type::NIL)
		&& (unit->GetUnit()->GetRulesParamFloat("resurrected", 0.f) != 0.f))
	{
		unit->GetTask()->GetManager()->Resurrected(unit);
	}

	// FIXME: Experimental. Remove?
	if (!IsLoadSave()) {
		script->UnitFinished(unit);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::UnitIdle(CCircuitUnit* unit)
{
	if (unit->IsStuck()) {
		return 0;  // signaling: OK
	}

	for (auto& module : modules) {
		module->UnitIdle(unit);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::UnitMoveFailed(CCircuitUnit* unit)
{
	if (unit->IsStuck()) {
		return 0;  // signaling: OK
	}

	if (unit->IsMoveFailed(lastFrame)) {
		TRY_UNIT(this, unit,
			unit->CmdStop();
			unit->CmdSetMoveState(CCircuitDef::MoveType::ROAM);
		)
//		Garbage(unit, "stuck");
		GetBuilderManager()->Enqueue(TaskB::Reclaim(IBuilderTask::Priority::NORMAL, unit));
	} else if (unit->GetTask()->GetType() != IUnitTask::Type::NIL) {
		unit->GetTask()->OnUnitMoveFailed(unit);
	}

	return 0;  // signaling: OK
}

void BarbRecordSiegeHit(CCircuitAI* circuit, const AIFloat3& srcPos);  // [SIEGE] MilitaryManager.cpp

int CCircuitAI::UnitDamaged(CCircuitUnit* unit, ICoreUnit::Id attackerId, int weaponId, AIFloat3 dir)
{
	unit->SetDamagedFrame(lastFrame);
	CEnemyInfo* attacker = GetEnemyInfo(attackerId);

	if (IsValidWeaponDefId(weaponId)) {
		if (attacker != nullptr) {
			CheckDecoy(attacker, weaponId);
		} else if ((dir != ZeroVector) && (GetFriendlyUnit(attackerId) == nullptr)) {
			CreateFakeEnemy(weaponId, unit->GetPos(lastFrame), dir);  // currently only for threatmap
		}
		// [SIEGE] long-range hit near home from an unseen or distant attacker: remember the estimated source
		float wRange = weaponDefs[weaponId].GetRange();
		const AIFloat3& hitPos = unit->GetPos(lastFrame);
		if ((wRange >= 600.f) && (hitPos.SqDistance2D(setupManager->GetBasePos()) < SQUARE(1500.f))) {
			if (attacker != nullptr) {
				if (attacker->GetPos().SqDistance2D(hitPos) >= SQUARE(600.f)) {
					BarbRecordSiegeHit(this, attacker->GetPos());
				}
			} else if ((dir != ZeroVector) && (GetFriendlyUnit(attackerId) == nullptr)) {
				BarbRecordSiegeHit(this, CTerrainManager::CorrectPosition(hitPos, dir, wRange));
			}
		}
	}

	for (auto& module : modules) {
		module->UnitDamaged(unit, attacker);
	}
	if (IsValidWeaponDefId(weaponId) && (GetFriendlyUnit(attackerId) == nullptr)) {  // batch12 [LEAK LOG]
		BarbMeasureHit(this, unit, attacker, weaponDefs[weaponId].GetRange());
	}
	if (IsValidWeaponDefId(weaponId) && unit->GetCircuitDef()->IsAbleToFly()) {  // batch16f
		BarbAirHit(this, unit, &weaponDefs[weaponId]);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::UnitDestroyed(CCircuitUnit* unit, CEnemyInfo* attacker)
{
	BarbMeasureLoss(this, unit, attacker);  // batch12 [OPP LOG]
	if (unit->GetCircuitDef()->IsRoleComm()) {  // [COMM DEATH LOG] - REMOVE BEFORE UPSTREAM
		LOG("[COMM DEATH LOG] ai=%d frame=%d distFromBase=%.0f", skirmishAIId, lastFrame,
				unit->GetPos(lastFrame).distance2D(setupManager->GetBasePos()));  // [COMM DEATH LOG] - REMOVE BEFORE UPSTREAM
		{  // [RUSH LOG] what killed the commander and what it had - REMOVE BEFORE UPSTREAM
			const springai::AIFloat3 dpos = unit->GetPos(lastFrame);
			std::map<std::string, int> foes;
			float foePower = 0.f;
			for (int eId : callback->GetEnemyUnitIdsIn(dpos, 900.f)) {
				CEnemyInfo* e = GetEnemyInfo(eId);
				if ((e != nullptr) && (e->GetCircuitDef() != nullptr)) {
					foes[e->GetCircuitDef()->GetDef()->GetName()]++;
					foePower += e->GetCircuitDef()->GetPower();
				}
			}
			int nearCnt = 0, army = 0;
			float nearPower = 0.f;
			for (auto& kv : GetTeamUnits()) {
				CCircuitDef* d = kv.second->GetCircuitDef();
				if (!d->IsMobile() || !d->IsAttacker() || d->IsRoleComm() || d->IsRoleBuilder() || (kv.second == unit)) {
					continue;
				}
				++army;
				if (kv.second->GetPos(lastFrame).SqDistance2D(dpos) < SQUARE(900.f)) {
					++nearCnt;
					nearPower += d->GetPower();
				}
			}
			std::string foeList;
			for (auto& f : foes) {
				foeList += f.first + "x" + std::to_string(f.second) + ",";
			}
			const std::string killer = ((attacker != nullptr) && (attacker->GetCircuitDef() != nullptr))
					? attacker->GetCircuitDef()->GetDef()->GetName() : std::string("unseen");
			LOG("[RUSH LOG] ai=%d frame=%d killer=%s foePower=%.0f foes=%s ownNear=%d ownNearPower=%.0f army=%d factories=%d metalIncome=%.1f",
					skirmishAIId, lastFrame, killer.c_str(), foePower, foeList.empty() ? "none" : foeList.c_str(), nearCnt, nearPower, army,
					factoryManager->GetFactoryCount(), economyManager->GetAvgMetalIncome());
		}
	}
	destroyed.insert(unit->GetId());
	for (auto& module : modules) {
		module->UnitDestroyed(unit, attacker);
	}

	// FIXME: Experimental. Remove?
	script->UnitDestroyed(unit);

	return 0;  // signaling: OK
}

int CCircuitAI::UnitGiven(ICoreUnit::Id unitId, int oldTeamId, int newTeamId)
{
	CEnemyInfo* enemy = GetEnemyInfo(unitId);
	if (enemy != nullptr) {
		allyTeam->DyingEnemy(enemy->GetData(), lastFrame);
	}

	// it might not have been given to us! Could have been given to another team
	if (teamId != newTeamId) {
		return 0;  // signaling: OK
	}

	CCircuitUnit* unit = GetOrRegTeamUnit(unitId);
	if (unit == nullptr) {
		return ERROR_UNIT_GIVEN;
	}

	TRY_UNIT(this, unit,
		unit->CmdStop();
		unit->CmdFireAtRadar(true);
		unit->GetUnit()->SetAutoRepairLevel(0);
		unit->GetUnit()->SetOn(true);
		if (unit->GetCircuitDef()->IsAbleToCloak()
			&& unit->GetCircuitDef()->GetCloakCost() < economyManager->GetAvgEnergyIncome() * 0.1f)
		{
			unit->CmdCloak(true);
		}
	)
	for (auto& module : modules) {
		module->UnitGiven(unit, oldTeamId, newTeamId);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::UnitCaptured(ICoreUnit::Id unitId, int oldTeamId, int newTeamId)
{
	// it might not have been captured from us! Could have been captured from another team
	if (teamId != oldTeamId) {
		return 0;  // signaling: OK
	}

	CCircuitUnit* unit = GetTeamUnit(unitId);
	if (unit == nullptr) {
		return ERROR_UNIT_CAPTURED;
	}

	for (auto& module : modules) {
		module->UnitCaptured(unit, oldTeamId, newTeamId);
	}

	UnregisterTeamUnit(unit);

	return 0;  // signaling: OK
}

int CCircuitAI::EnemyEnterLOS(CEnemyInfo* enemy)
{
	bool isSuddenThreat = mapManager->IsSuddenThreat(enemy->GetData());

	allyTeam->EnemyEnterLOS(enemy->GetData(), this);

	if (!isSuddenThreat) {
		return 0;  // signaling: OK
	}
	// Force unit's reaction
	auto& friendlies = callback->GetFriendlyUnitIdsIn(enemy->GetPos(), 1000.0f);
	if (friendlies.empty()) {
		return 0;  // signaling: OK
	}
	for (int fId : friendlies) {
		CCircuitUnit* unit = GetTeamUnit(fId);
		if ((unit != nullptr) && (unit->GetTask()->GetType() != IUnitTask::Type::NIL)) {
			unit->ForceUpdate(lastFrame + THREAT_UPDATE_RATE);
		}
	}

	militaryManager->AddPointOfInterest(enemy);

	return 0;  // signaling: OK
}

int CCircuitAI::EnemyLeaveLOS(CEnemyInfo* enemy)
{
	allyTeam->EnemyLeaveLOS(enemy->GetData(), this);

	return 0;  // signaling: OK
}

int CCircuitAI::EnemyEnterRadar(CEnemyInfo* enemy)
{
	allyTeam->EnemyEnterRadar(enemy->GetData(), this);

	return 0;  // signaling: OK
}

int CCircuitAI::EnemyLeaveRadar(CEnemyInfo* enemy)
{
	allyTeam->EnemyLeaveRadar(enemy->GetData(), this);

	return 0;  // signaling: OK
}

int CCircuitAI::EnemyDamaged(CEnemyInfo* enemy)
{
	// NOTE: Whole threat map updates in a fraction of a second, through polling
	return 0;  // signaling: OK
}

int CCircuitAI::EnemyDestroyed(CEnemyInfo* enemy)
{
	allyTeam->EnemyDestroyed(enemy->GetData(), this);

	militaryManager->DelPointOfInterest(enemy);

	return 0;  // signaling: OK
}

int CCircuitAI::PlayerCommand(const std::vector<CCircuitUnit*>& units)
{
	for (CCircuitUnit* unit : units) {
		if ((unit != nullptr)
			&& (unit->GetTask()->GetType() != IUnitTask::Type::NIL)  // ignore orders to nanoframes
			&& (unit->GetTask()->GetType() != IUnitTask::Type::PLAYER))
		{
			unit->GetTask()->GetManager()->AssignPlayerTask(unit);
		}
	}

	return 0;  // signaling: OK
}

//int CCircuitAI::CommandFinished(CCircuitUnit* unit, int commandTopicId, springai::Command* cmd)
//{
//	for (auto& module : modules) {
//		module->CommandFinished(unit, commandTopicId);
//	}
//
//	return 0;  // signaling: OK
//}

int CCircuitAI::Load(std::istream& is)
{
	isSavegame = true;
	isLoadSave = true;

//	if (mergeTask != nullptr) {
//		scheduler->RemoveJob(mergeTask);
//	}

	uint32_t versionLoad;
	utils::binary_read(is, versionLoad);
	if (versionLoad != VERSION_SAVE) {
		return ERROR_LOAD;
	}
	utils::binary_read(is, lastFrame);
	utils::binary_read(is, sideId);

	auto units = callback->GetTeamUnits();
	for (Unit* u : units) {
		ICoreUnit::Id unitId = u->GetUnitId();
		if (GetTeamUnit(unitId) != nullptr) {
			delete u;
			continue;
		}
		CCircuitUnit* unit = RegisterTeamUnit(unitId, u);
		UnitCreated(unit, nullptr);  // NOTE: NIL task assigned only on UnitCreated
		if (!u->IsBeingBuilt()) {
			UnitFinished(unit);
		}
	}
	for (auto& kv : teamUnits) {
		CCircuitUnit* unit = kv.second;
		if (unit->GetUnit()->GetRulesParamFloat("disableAiControl", 0) > 0.f) {
			UnitControl(unit, false);
		}
	}

	auto& enemies = callback->GetEnemyUnits();
	for (Unit* e : enemies) {
		if (GetEnemyInfo(e->GetUnitId()) != nullptr) {
			delete e;
			continue;
		}
		CEnemyInfo* enemy = RegisterEnemyInfo(e);
		if (enemy != nullptr) {
			EnemyEnterRadar(enemy);
			if (enemy->GetCircuitDef() != nullptr) {
				EnemyEnterLOS(enemy);
			}
		}
	}
#ifdef DEBUG_SAVELOAD
	LOG("%s | versionLoad=%i | lastFrame=%i | sideId=%i | defs=%i | units=%i | enemies=%i", __PRETTY_FUNCTION__,
			versionLoad, lastFrame, sideId, GetCircuitDefs().size(), teamUnits.size(), enemyInfos.size());
#endif

	for (auto& module : modules) {
		is >> *module;
	}
	for (auto& module : modules) {
		module->LoadScript(is);
	}

	isLoadSave = false;
	return 0;  // signaling: OK
}

int CCircuitAI::Save(std::ostream& os)
{
	utils::binary_write(os, VERSION_SAVE);
	utils::binary_write(os, lastFrame);
	utils::binary_write(os, sideId);
#ifdef DEBUG_SAVELOAD
	LOG("%s | VERSION_SAVE=%i | lastFrame=%i | sideId=%i | defs=%i", __PRETTY_FUNCTION__, VERSION_SAVE, lastFrame, sideId, GetCircuitDefs().size());
#endif

	for (auto& module : modules) {
		os << *module;
	}
	for (auto& module : modules) {
		module->SaveScript(os);
	}

	return 0;  // signaling: OK
}

int CCircuitAI::LuaMessage(const char* inData)
{
	script->LuaMessage(inData);
	return 0;  // signaling: OK
}

bool CCircuitAI::InitSide()
{
	sideName = game->GetTeamSide(teamId);
	if (!gameAttribute->GetSideMasker().HasType(sideName)) {
		sideName = gameAttribute->GetSideMasker().GetName(0);
		if (sideName.empty()) {
			return false;
		}
	}
	sideId = gameAttribute->GetSideMasker().GetType(sideName);
	return true;
}

void CCircuitAI::SetSide(const std::string& name)
{
	const CMaskHandler::MaskName& masks = gameAttribute->GetSideMasker().GetMasks();
	auto it = masks.find(name);
	if (it != masks.end()) {
		sideName = name;
		sideId = it->second.type;
	}
}

CCircuitUnit* CCircuitAI::GetOrRegTeamUnit(ICoreUnit::Id unitId)
{
	CCircuitUnit* unit = GetTeamUnit(unitId);
	if (unit != nullptr) {
		return unit;
	}

	return RegisterTeamUnit(unitId);
}

CCircuitUnit* CCircuitAI::RegisterTeamUnit(ICoreUnit::Id unitId)
{
	Unit* u = WrappUnit::GetInstance(skirmishAIId, unitId);
	if (u == nullptr) {
		return nullptr;
	}

	return RegisterTeamUnit(unitId, u);
}

CCircuitUnit* CCircuitAI::RegisterTeamUnit(ICoreUnit::Id unitId, Unit* u)
{
	// TODO: ZKUnitFactory, BARUnitFactory, EtcUnitFactory due to differences
	//       in Unit->ExecuteCustomCommand()
	//       Factory produces ZKUnit, BARUnit, EtcUnit inherited from CircuitUnit
	CCircuitDef* cdef = GetCircuitDef(GetCallback()->Unit_GetDefId(unitId));
	CCircuitUnit* unit = new CCircuitUnit(this, unitId, u, cdef);

	SArea* area;
	bool isValid;
	std::tie(area, isValid) = terrainManager->GetCurrentMapArea(cdef, unit->GetPos(lastFrame));
	unit->SetArea(area);

	teamUnits[unitId] = unit;
	cdef->Inc();

	// FIXME: Sometimes area where factory is placed is not suitable for its units.
	//        There Garbage() can cause infinite start-cancel loop.
//	if (!isValid) {
//		Garbage(unit, "useless");
//	}
	return unit;
}

void CCircuitAI::UnregisterTeamUnit(CCircuitUnit* unit)
{
	teamUnits.erase(unit->GetId());
	unit->GetCircuitDef()->Dec();

	/*(unit->GetTask() == nullptr) ? DeleteTeamUnit(unit) : */unit->SetIsDead();
}

void CCircuitAI::DeleteTeamUnit(CCircuitUnit* unit)
{
	garbage.erase(unit);
	delete unit;
}

void CCircuitAI::GiveUnits(std::vector<CCircuitUnit*>&& units, int newTeamId)
{
	// NOTE: See notes in MobileSlave or other economy->SendUnits places
	std::vector<Unit*> migrants;
	migrants.reserve(units.size());
	for (CCircuitUnit* unit : units) {
		migrants.push_back(unit->GetUnit());
		// Units only marked for deletion, should be safe
		UnitDestroyed(unit, nullptr);
		UnregisterTeamUnit(unit);
	}
	economy->SendUnits(migrants, newTeamId);
}

void CCircuitAI::Garbage(CCircuitUnit* unit, const char* reason)
{
	// NOTE: Happens because engine can send EVENT_UNIT_FINISHED after EVENT_UNIT_DESTROYED.
	//       Engine should not send events with isDead units.
	garbage.insert(unit);
#ifdef DEBUG_LOG
	LOG("AI: %i | Garbage unit: %i | reason: %s", skirmishAIId, unit->GetId(), reason);
#endif
}

CCircuitUnit* CCircuitAI::GetTeamUnit(ICoreUnit::Id unitId) const
{
	auto it = teamUnits.find(unitId);
	return (it != teamUnits.end()) ? it->second : nullptr;
}

CAllyUnit* CCircuitAI::GetFriendlyUnit(Unit* u) const
{
	if (u->GetTeam() == teamId) {
		return GetTeamUnit(u->GetUnitId());
	} else if (u->GetAllyTeam() == allyTeamId) {
		return allyTeam->GetFriendlyUnit(u->GetUnitId());
	}

	return nullptr;
}

std::pair<CAllyUnit*, bool> CCircuitAI::GetTeamOrAllyUnit(springai::Unit* u) const
{
	if (u->GetTeam() == teamId) {
		return std::make_pair(GetTeamUnit(u->GetUnitId()), true);
	} else if (u->GetAllyTeam() == allyTeamId) {
		return std::make_pair(allyTeam->GetFriendlyUnit(u->GetUnitId()), false);
	}

	return std::make_pair(nullptr, false);
}

std::pair<CEnemyInfo*, bool> CCircuitAI::RegisterEnemyInfo(ICoreUnit::Id unitId, bool isInLOS)
{
	CEnemyInfo* unit = GetEnemyInfo(unitId);
	if (unit != nullptr) {
		if (isInLOS && !allyTeam->EnemyInLOS(unit->GetData(), this)) {
			return std::make_pair(nullptr, false);
		}
		return std::make_pair(unit, true);
	}

	CEnemyUnit* data;
	bool isReal;
	std::tie(data, isReal) = allyTeam->RegisterEnemyUnit(unitId, isInLOS, this);
	if (data == nullptr) {
		return std::make_pair(nullptr, isReal);
	}

	unit = new CEnemyInfo(data);
	enemyInfos[unitId] = unit;

	return std::make_pair(unit, true);
}

CEnemyInfo* CCircuitAI::RegisterEnemyInfo(Unit* e)
{
	CEnemyUnit* data = allyTeam->RegisterEnemyUnit(e, this);
	if (data == nullptr) {
		return nullptr;
	}

	CEnemyInfo* unit = new CEnemyInfo(data);
	enemyInfos[unit->GetId()] = unit;

	return unit;
}

void CCircuitAI::UnregisterEnemyInfo(CEnemyInfo* enemy)
{
	allyTeam->UnregisterEnemyUnit(enemy->GetData(), this);
	enemyInfos.erase(enemy->GetId());
	delete enemy;
}

void CCircuitAI::CreateFakeEnemy(int weaponId, const AIFloat3& startPos, const AIFloat3& dir)
{
	const SWeaponToUnitDef& wuDef = weaponToUnitDefs[weaponId];
	if (wuDef.ids.empty()) {
		return;
	}
	float range = weaponDefs[weaponId].GetRange();
	const AIFloat3 enemyPos = CTerrainManager::CorrectPosition(startPos, dir, range);  // range adjusted
	CEnemyUnit* enemy = allyTeam->GetEnemyOrFakeIn(startPos, dir, range, enemyPos, range * 0.2f, wuDef.ids);
	if (enemy == nullptr) {
		int timeout = lastFrame;
		CCircuitDef::Id defId;
		if (wuDef.mobileIds.empty()) {  // static
			timeout += FRAMES_PER_SEC * 60 * 20;
			defId = *wuDef.staticIds.begin();
		} else {
			timeout += FRAMES_PER_SEC * 60 * 1;
			defId = *wuDef.mobileIds.begin();
		}
		allyTeam->RegisterEnemyFake(defId, enemyPos, timeout);
	} else if (enemy->IsBeingBuilt()) {
		enemy->SetBeingBuilt(false);
		enemy->SetHealth(enemy->GetCircuitDef()->GetHealth());
		GetThreatMap()->SetEnemyUnitThreat(enemy);
	}
}

void CCircuitAI::CheckDecoy(CEnemyInfo* enemy, int weaponId)
{
	CCircuitDef* edef = enemy->GetCircuitDef();
	if ((edef != nullptr) && edef->IsDecoy()) {
		const SWeaponToUnitDef& wuDef = weaponToUnitDefs[weaponId];
		if (!wuDef.ids.empty()) {
			allyTeam->UpdateInLOS(enemy->GetData(), *wuDef.ids.begin());
		}
	}
}

CEnemyInfo* CCircuitAI::GetEnemyInfo(ICoreUnit::Id unitId) const
{
	auto it = enemyInfos.find(unitId);
	return (it != enemyInfos.end()) ? it->second : nullptr;
}

bool CCircuitAI::UnitControl(CCircuitUnit* unit, bool isEnable)
{
	if ((unit == nullptr)/* || (unit->GetTask()->GetType() == IUnitTask::Type::NIL)*/) {
		return false;
	}
	if (isEnable) {
		if (unit->GetTask()->GetType() != IUnitTask::Type::PLAYER) {
			return false;
		}
		unit->GetTask()->RemoveAssignee(unit);
	} else {
		ITaskModule* mgr = unit->GetTask()->GetManager();
		mgr->AssignTask(unit, new CPlayerTask(mgr));
	}
	return true;
}

void CCircuitAI::UpdateActions()
{
	if (actionIterator >= actionUnits.size()) {
		actionIterator = 0;
	}

	// stagger the Update's
	unsigned int n = (actionUnits.size() / ACTION_UPDATE_RATE) + 1;

	while ((actionIterator < actionUnits.size()) && (n != 0)) {
		CCircuitUnit* unit = actionUnits[actionIterator];
		if (unit->IsDead()) {
			actionUnits[actionIterator] = actionUnits.back();
			actionUnits.pop_back();
			DeleteTeamUnit(unit);
		} else {
			if (unit->GetTask()->GetType() != IUnitTask::Type::PLAYER) {
				unit->Update(this);
				--n;
			}
			++actionIterator;
		}
	}
}

std::string CCircuitAI::InitOptions()
{
	OptionValues* options = skirmishAI->GetOptionValues();
	const char* value;

	value = options->GetValueByKey("cheating");
	if (value != nullptr) {
		isCheating = StringToBool(value);
	}

	value = options->GetValueByKey("comm_merge");
	if (value != nullptr) {
		isCommMerge = StringToBool(value);
	}

	value = options->GetValueByKey("ally_base");
	if (value != nullptr) {
		isAllyBaseAvoid = StringToBool(value);
	}

	if (!gameAttribute->IsInitialized()) {
		value = options->GetValueByKey("random_seed");
		unsigned int seed = (value != nullptr) ? StringToInt(value) : time(nullptr);
		gameAttribute->Init(seed);
	}

	value = options->GetValueByKey("profile");
	std::string profile = ((value != nullptr) && strlen(value) > 0) ? value : "";

	delete options;
	return profile;
}

CCircuitDef* CCircuitAI::GetCircuitDef(const char* name)
{
	auto it = defsByName.find(name);
	// NOTE: For the sake of AI's health it should not return nullptr
	return (it != defsByName.end()) ? it->second : nullptr;
}

void CCircuitAI::InitRoles()
{
	for (const auto& kv : CCircuitDef::GetRoleNames()) {
		BindRole(kv.second.type, kv.second.type);
	}
}

void CCircuitAI::InitUnitDefs(const CCircuitDef::SArmorInfo& armor, float& outDcr)
{
	gameAttribute->GetTerrainData().Init(this);

	Resource* resM = callback->GetResourceByName(RES_NAME_METAL);
	Resource* resE = callback->GetResourceByName(RES_NAME_ENERGY);
	outDcr = 0.f;

	auto unitDefs = callback->GetUnitDefs();
	defsById.reserve(unitDefs.size());

	for (UnitDef* ud : unitDefs) {
		auto options = ud->GetBuildOptions();
		std::unordered_set<CCircuitDef::Id> opts;
		for (UnitDef* buildDef : options) {
			opts.insert(buildDef->GetUnitDefId());
			delete buildDef;
		}
		// new CCircuitDef(this, ud, opts, resM, resE, armor);
		defsById.emplace_back(this, ud, opts, resM, resE, armor);

		defsByName[ud->GetName()] = &defsById.back();

		const float dcr = ud->GetDecloakDistance();
		if (outDcr < dcr) {
			outDcr = dcr;
		}
	}

	delete resM;
	delete resE;

	for (CCircuitDef& cdef : GetCircuitDefs()) {
		cdef.Init(this);
	}
}

void CCircuitAI::BindUnitToWeaponDefs(CCircuitDef::Id unitDefId, const std::set<CWeaponDef::Id>& weaponDefs, bool isMobile)
{
	if (isMobile) {
		for (CWeaponDef::Id weaponDefId : weaponDefs) {
			SWeaponToUnitDef& wuDef = weaponToUnitDefs[weaponDefId];
			wuDef.mobileIds.insert(unitDefId);
			wuDef.ids.insert(unitDefId);
		}
	} else {
		for (CWeaponDef::Id weaponDefId : weaponDefs) {
			SWeaponToUnitDef& wuDef = weaponToUnitDefs[weaponDefId];
			wuDef.staticIds.insert(unitDefId);
			wuDef.ids.insert(unitDefId);
		}
	}
}

void CCircuitAI::InitWeaponDefs()
{
	Resource* resM = callback->GetResourceByName(RES_NAME_METAL);
	Resource* resE = callback->GetResourceByName(RES_NAME_ENERGY);
	auto weapDefs = callback->GetWeaponDefs();
	weaponDefs.reserve(weapDefs.size());
	for (WeaponDef* wd : weapDefs) {
		// new CWeaponDef(wd, resM, resE);
		weaponDefs.emplace_back(wd, resM, resE);
	}
	delete resM;
	delete resE;
	weaponToUnitDefs.resize(weapDefs.size());
}

CThreatMap* CCircuitAI::GetThreatMap() const
{
	return mapManager->GetThreatMap();
}

CInfluenceMap* CCircuitAI::GetInflMap() const
{
	return mapManager->GetInflMap();
}

int CCircuitAI::GetEnemyTeamSize() const
{
	return callback->GetEnemyTeamSize();
}

void CCircuitAI::CreateGameAttribute()
{
	if (gameAttribute == nullptr) {
		gameAttribute = std::unique_ptr<CGameAttribute>(new CGameAttribute());
		CCircuitDef::InitStatic(this, &gameAttribute->GetRoleMasker(), &gameAttribute->GetAttrMasker());
	}
	gaCounter++;
	gameAttribute->RegisterAI(this);
}

void CCircuitAI::DestroyGameAttribute()
{
	gameAttribute->UnregisterAI(this);
	if (gaCounter <= 1) {
		if (gameAttribute != nullptr) {
			gameAttribute = nullptr;  // deletes singleton here;
		}
		gaCounter = 0;
	} else {
		gaCounter--;
	}
}

void CCircuitAI::PrepareAreaUpdate()
{
	GetPathfinder()->SetAreaUpdated(false);  // one pathfinder for few allies
	GetEnemyManager()->SetAreaUpdated(false);  // one enemy manager for few allies
}

} // namespace circuit
