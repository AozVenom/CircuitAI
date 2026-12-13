/*
 * MilitaryTask.cpp
 *
 *  Created on: Apr 10, 2020
 *      Author: rlcevg
 */

#include "task/builder/CombatTask.h"
#include "module/MilitaryManager.h"
#include "terrain/TerrainManager.h"
#include "resource/MetalManager.h"  // batch17o5a [STUCK START]
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "util/Utils.h"
#include "setup/SetupManager.h"  // [COMM LEASH]
#include "unit/enemy/EnemyUnit.h"  // [COMM LEASH]
#include "map/MapManager.h"  // [SAFE RADIUS]
#include "unit/CircuitDef.h"  // [SAFE RADIUS]
#include "map/OpponentHeatMap.h"  // [EXPOSURE]
#include "module/EconomyManager.h"  // [HOME RESERVE]
#include "module/BuilderManager.h"  // [COMM WATCH]
#include "task/builder/BuilderTask.h"  // [COMM WATCH]
#include "scheduler/Scheduler.h"  // [COMM WATCH]
#include <vector>  // [COMM WATCH]

#include <algorithm>  // [SAFE RADIUS]
#include <limits>  // [SAFE RADIUS]

#include <map>  // [COMM LEASH]

#include "map/ThreatMap.h"  // batch17o [COMM ESCAPE]
#include "spring/SpringMap.h"  // batch17L [LAVA]
#include "Log.h"  // batch17o: circuit->LOG
#include "unit/enemy/EnemyManager.h"  // batch17o
#include <cstring>  // batch17o
#include <string>  // batch17o
#include "map/InfluenceMap.h"  // batch17o
#include "task/RetreatTask.h"  // batch17o
#include <set>  // batch17o
#include <cstdlib>  // batch17o
#include <cmath>  // batch17o
#include "AISCommands.h"

namespace circuit {

using namespace springai;
using namespace terrain;

CCombatTask::CCombatTask(ITaskModule* mgr, float powerMod)
		: IFighterTask(mgr, FightType::DEFEND, powerMod)
{
}

CCombatTask::~CCombatTask()
{
}

void CCombatTask::RemoveAssignee(CCircuitUnit* unit)
{
	IFighterTask::RemoveAssignee(unit);
	if (units.empty()) {
		manager->AbortTask(this);
	}
}

void CCombatTask::Start(CCircuitUnit* unit)
{
	Execute(unit);
}

void CCombatTask::Update()
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();

	if ((++updCount % 2 == 0) && (frame >= lastTouched + FRAMES_PER_SEC)) {
		lastTouched = frame;
		decltype(units) tmpUnits = units;
		for (CCircuitUnit* unit : tmpUnits) {
			Execute(unit);
		}
	}
}

void CCombatTask::Execute(CCircuitUnit* unit)
{
	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	const AIFloat3& pos = unit->GetPos(frame);
	SetTarget(nullptr);  // make adequate enemy->GetTasks().size()
	SetTarget(FindTarget(unit, pos));

	if (GetTarget() == nullptr) {
		RemoveAssignee(unit);
		return;
	}

	if (unit->Blocker() != nullptr) {
		return;  // Do not interrupt current action
	}

	const AIFloat3& position = GetTarget()->GetPos();
	CCircuitDef* cdef = unit->GetCircuitDef();
	const float range = std::max(unit->GetUnit()->GetMaxRange(), /*unit->IsUnderWater(frame) ? cdef->GetSonarRadius() : */cdef->GetLosRadius());
	if (position.SqDistance2D(pos) < range) {
		unit->Attack(GetTarget(), GetTarget()->GetUnit()->IsCloaked(), frame + FRAMES_PER_SEC * 60);
	} else {
		const AIFloat3 velLead = GetTarget()->GetVel() * FRAMES_PER_SEC * 3;
		const AIFloat3 lead = velLead.SqLength2D() < SQUARE(300.f)
				? velLead
				: AIFloat3(AIFloat3(GetTarget()->GetVel()).Normalize2D() * 300.f);
		AIFloat3 leadPos = position + lead;
		CTerrainManager::CorrectPosition(leadPos);
		TRY_UNIT(circuit, unit,
			unit->CmdMoveTo(leadPos, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 60);
		)
	}
}

CEnemyInfo* CCombatTask::FindTarget(CCircuitUnit* unit, const AIFloat3& pos)
{
	CCircuitAI* circuit = manager->GetCircuit();
	CEnemyInfo* target = circuit->GetMilitaryManager()->FindBCombatTarget(unit, pos, powerMod, false);
	return IsCommLeashed(circuit, unit, target) ? nullptr : target;  // [COMM LEASH]
}

// [HOME RESERVE] per-AI base state, refreshed with the safe radius (every 2s)
struct SHomeState {
	bool exposed = false;
	float peakPressure = 0.f;  // strongest enemy force seen near base in the last 2 min
	int peakFrame = -100000;
	float defCost = 0.f;       // value of finished defenses within 1200 of base
	float armyPeak = 0.f;      // our biggest army value in the last 3 min
	int armyPeakFrame = -100000;
	float mexPeak = 0.f;       // [ECO RECOVER] most extractors we had in the last 4 min
	int mexPeakFrame = -100000;
	float mexes = 0.f;         // extractors we have now
	bool recovering = false;
};
static std::map<int, SHomeState> homeStates;
// batch17o [COMM ESCAPE] (17o) base overrun by a force the commander can't fight -> run to the safest own spot
struct SCommEscape {
	int until = -1;
	AIFloat3 pos = -RgtVector;
	int lastLog = -100000;
	int started = -1;
	float hp[3] = {1.f, 1.f, 1.f};  // batch17o4: commander health 2s, 4s, 6s ago (ring)
	int hpI = 0;
	AIFloat3 avoidPos = -RgtVector;  // batch17o6 [COMM AVOID] where it was last hit
	int avoidUntil = -1;
};
static std::map<int, SCommEscape> commEscapes;
// batch17o [ENDGAME] (17p) known rivals left: fewer rivals -> smaller home reserve
struct SEndgame {
	int known = 0;
	int maxKnown = 0;
	int level = 0;
	int lowSince = -1;  // batch17o2: frame the conditions first fell below the current level
};
static std::map<int, SEndgame> endgames;
static float BarbEnvF(const char* name, float def)  // batch17o
{
	const char* v = getenv(name);
	return (v != nullptr) ? (float)atof(v) : def;
}
static bool BarbOffCT(const CCircuitAI* c, const char* name)  // batch17o: set = off; "ai3,ai5" = off for those AIs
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
bool BarbCommEscape(CCircuitAI* c, AIFloat3* pos)  // batch17o: used by RetreatTask
{
	auto it = commEscapes.find(c->GetSkirmishAIId());
	if ((it == commEscapes.end()) || (c->GetLastFrame() > it->second.until) || !geom::is_valid(it->second.pos)) {
		return false;
	}
	if (pos != nullptr) {
		*pos = it->second.pos;
	}
	return true;
}
bool BarbCommAvoid(CCircuitAI* c, const AIFloat3& p)  // batch17o6 [COMM AVOID] used by BuilderManager::MakeCommTask
{
	if (BarbOffCT(c, "BARB_NO_COMM_AVOID")) {
		return false;
	}
	auto it = commEscapes.find(c->GetSkirmishAIId());
	if ((it == commEscapes.end()) || (c->GetLastFrame() > it->second.avoidUntil) || !geom::is_valid(it->second.avoidPos)) {
		return false;
	}
	return p.SqDistance2D(it->second.avoidPos) < SQUARE(BarbEnvF("BARB_COMM_AVOID_R", 700.f));
}
int BarbEndgameLevelPub(CCircuitAI* c);  // batch17o5b
static int BarbEndgameLevel(CCircuitAI* c)  // batch17o
{
	auto it = endgames.find(c->GetSkirmishAIId());
	return (it == endgames.end()) ? 0 : it->second.level;
}
int BarbEndgameLevelPub(CCircuitAI* c)  // batch17o5b: for the air code
{
	return BarbEndgameLevel(c);
}

// [SAFE RADIUS] Starts tight (tighter for exposed spawns), widens with porc near base, game time and
// quiet time (no enemies at base), collapses while the base is under attack. Recomputed every 2s per AI.
float CCombatTask::GetCommSafeRadius(CCircuitAI* circuit, CCircuitUnit* unit)
{
	struct SSafe {
		int frame = -100000;
		int lastPressure = -FRAMES_PER_SEC * 120;  // start "quiet"
		float radius = 600.f;
		int anchor = -1;
	};
	static std::map<int, SSafe> states;
	SSafe& s = states[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	if (frame - s.frame >= FRAMES_PER_SEC * 2) {
		s.frame = frame;
		CSetupManager* setupMgr = circuit->GetSetupManager();
		const AIFloat3& basePos = setupMgr->GetBasePos();
		const AIFloat3& startPos = setupMgr->GetStartPos();
		const AIFloat3 center = CTerrainManager::GetTerrainCenter();
		const float maxDist = center.distance2D(AIFloat3(0.f, 0.f, 0.f));
		// [EXPOSURE] 2+ rivals with known buildings within 1600 of base = exposed (crowded spawn);
		// a central start stays exposed unless scouting finds no rival within 1600
		int rivals = 0;
		float nearestRival = -1.f, dummyPressure = 0.f;
		COpponentHeatMap* heatMap = circuit->GetMapManager()->GetHeatMap();
		if (heatMap != nullptr) {
			heatMap->GetExposure(basePos, 1600.f, 1000.f, &rivals, &nearestRival, &dummyPressure);
		}
		const bool centralStart = (maxDist > 0.f) && (1.f - startPos.distance2D(center) / maxDist >= 0.38f);
		const bool exposed = (rivals >= 2) || centralStart;

		// Pressure: known armed mobile enemies near base right now, each counted once
		float pressure = 0.f;
		for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
			const CEnemyUnit* e = ekv.second;
			if (e->IsHidden() || !e->IsInRadarOrLOS()) continue;
			const CCircuitDef* ed = e->GetCircuitDef();
			if ((ed != nullptr) && !ed->IsMobile()) continue;
			if (e->GetPos().SqDistance2D(basePos) < SQUARE(1000.f)) {
				pressure += ((ed != nullptr) && ed->IsRoleComm()) ? std::min(e->GetCost(), 300.f) : std::max(e->GetCost(), 1.f);  // [THREAT FIX] commander counts 300
			}
		}
		if (pressure > 150.f) {
			s.lastPressure = frame;
		}

		int defNear = 0, comms = 0;
		std::vector<int> commIds;  // [COMM WATCH]
		float defCost = 0.f;  // [HOME RESERVE]
		float anchorSq = std::numeric_limits<float>::max();
		s.anchor = -1;
		for (const auto& ukv : circuit->GetTeamUnits()) {
			CCircuitUnit* u = ukv.second;
			CCircuitDef* d = u->GetCircuitDef();
			if ((d == nullptr) || !u->IsFinished()) continue;
			if (d->IsRoleComm()) {
				++comms;
				commIds.push_back(u->GetId());  // [COMM WATCH]
				const float sq = u->GetPos(frame).SqDistance2D(basePos);
				if (sq < anchorSq) {
					anchorSq = sq;
					s.anchor = u->GetId();
				}
				continue;
			}
			if (!d->IsMobile() && d->IsAttacker() && (u->GetPos(frame).SqDistance2D(basePos) < SQUARE(1200.f))) {
				++defNear;
				defCost += d->GetCostM();  // [HOME RESERVE]
			}
		}

		const float minute = frame / (FRAMES_PER_SEC * 60.f);
		const float quietMin = (frame - s.lastPressure) / (FRAMES_PER_SEC * 60.f);
		float r = exposed ? 600.f : 800.f;
		r += std::min(800.f, 100.f * defNear);                      // porc near base widens it
		r += std::min(800.f, std::max(0.f, minute - 4.f) * 100.f);   // later game widens it
		if (quietMin < 1.f) {
			r = exposed ? 500.f : 600.f;                            // under attack (or just was): stay home
		} else if (quietMin < 2.f) {
			r *= 0.75f;                                             // recovering
		}
		s.radius = std::max(500.f, std::min(2500.f, r));
		// [COMM WATCH] A commander whose build/reclaim job lies outside its safe radius (the radius shrank
		// under attack after the job was given, or a reclaim job wandered off) gets a new job inside it.
		// Before: commanders died 700-1400 from base to enemy turrets/commanders while reclaiming or building.
		for (int cid : commIds) {
			CCircuitUnit* cu = circuit->GetTeamUnit(cid);
			if ((cu == nullptr) || (cu->GetTask() == nullptr) || (cu->GetTask()->GetType() != IUnitTask::Type::BUILDER)) {
				continue;
			}
			IBuilderTask* bt = static_cast<IBuilderTask*>(cu->GetTask());
			const IBuilderTask::BuildType bty = bt->GetBuildType();
			if ((bty == IBuilderTask::BuildType::FACTORY) || (bty >= IBuilderTask::BuildType::_SIZE_)) {
				continue;  // factory, or patrol/guard/combat/wait (combat has its own leash)
			}
			const float cr = ((s.anchor < 0) || (cid == s.anchor)) ? s.radius : std::min(3500.f, s.radius * 2.f);
			const AIFloat3& tp = bt->GetPosition();
			const bool farJob = geom::is_valid(tp) && ((tp.SqDistance2D(basePos) > SQUARE(cr + 250.f))
					|| BarbCommAvoid(circuit, tp));  // batch17o6 [COMM AVOID] a job where it was just hit

			const bool isCollect = (bty == IBuilderTask::BuildType::RECLAIM) || (bty == IBuilderTask::BuildType::RESURRECT)
					|| (bty == IBuilderTask::BuildType::REPAIR);
			const bool farComm = isCollect && (cu->GetPos(frame).SqDistance2D(basePos) > SQUARE(cr + 400.f));
			if (!farJob && !farComm) {
				continue;
			}
			IUnitTask* oldTask = bt;
			circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([circuit, cid, oldTask]() {
				CCircuitUnit* unit = circuit->GetTeamUnit(cid);
				if ((unit == nullptr) || (unit->GetTask() != oldTask)) {
					return;
				}
				CBuilderManager* builderMgr = circuit->GetBuilderManager();
				IUnitTask* newTask = builderMgr->MakeTask(unit);  // the commander's task picker keeps jobs inside the radius
				if ((newTask != nullptr) && (newTask != oldTask)) {
					builderMgr->AssignTask(unit, newTask);
				}
			}), 1);
		}
		if (!BarbOffCT(circuit, "BARB_NO_STUCK_START") && (frame >= FRAMES_PER_SEC * 90) && !commIds.empty()) {  // batch17o5a [STUCK START]
			struct SStuck {
				int state = 0;  // 0 watching, 1 relocated, 2 done
				int at = 0;
			};
			static std::map<int, SStuck> stucks;
			SStuck& st = stucks[circuit->GetSkirmishAIId()];
			if (st.state < 2) {
				int statics = 0;
				for (const auto& ukv : circuit->GetTeamUnits()) {
					CCircuitDef* d = ukv.second->GetCircuitDef();
					if ((d != nullptr) && !d->IsMobile() && ukv.second->IsFinished()) {
						++statics;
					}
				}
				CCircuitUnit* cu = circuit->GetTeamUnit(commIds.front());
				if (statics > 0) {
					if (st.state == 1) {
						circuit->LOG("[STUCK START] ai=%d t=%d:%02d RECOVERED statics=%d", circuit->GetSkirmishAIId(),
								frame / 1800, frame % 1800 / 30, statics);
					}
					st.state = 2;
				} else if ((st.state == 0) && (cu != nullptr)) {
					const AIFloat3 cpos = cu->GetPos(frame);
					CTerrainManager* tm = circuit->GetTerrainManager();
					terrain::SArea* area;
					bool valid;
					std::tie(area, valid) = tm->GetCurrentMapArea(cu->GetCircuitDef(), cpos);
					int reach = 0, total = 0;
					float bestD = std::numeric_limits<float>::max();
					AIFloat3 bestP = -RgtVector;
					for (const auto& spot : circuit->GetMetalManager()->GetSpots()) {
						const float d = spot.position.distance2D(cpos);
						if (d > 2500.f) continue;
						++total;
						if (valid && tm->CanMoveToPos(area, spot.position)) {
							++reach;
							if ((d > 150.f) && (d < bestD)) {
								bestD = d;
								bestP = spot.position;
							}
						}
					}
					IUnitTask* ct = cu->GetTask();
					circuit->LOG("[STUCK START] ai=%d t=%d:%02d nothing built: comm=(%.0f,%.0f) task=%d areaValid=%d mexSpots<2500=%d reachable=%d %s",
							circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, cpos.x, cpos.z,
							(ct != nullptr) ? (int)ct->GetType() : -1, valid ? 1 : 0, total, reach,
							geom::is_valid(bestP) ? "-> moving to nearest reachable spot" : "-> no reachable spot");
					if (geom::is_valid(bestP)) {  // reuse the escape mechanism: retreat task to that spot for 45s
						SCommEscape& ce = commEscapes[circuit->GetSkirmishAIId()];
						ce.pos = bestP;
						ce.until = frame + FRAMES_PER_SEC * 45;
						ce.started = frame;
						const int cid = commIds.front();
						IUnitTask* oldTask = ct;
						if ((ct != nullptr) && (ct->GetType() != IUnitTask::Type::RETREAT)) {
							circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([circuit, cid, oldTask]() {
								CCircuitUnit* unit = circuit->GetTeamUnit(cid);
								if ((unit == nullptr) || (unit->GetTask() != oldTask)) {
									return;
								}
								CBuilderManager* builderMgr = circuit->GetBuilderManager();
								builderMgr->AssignTask(unit, builderMgr->EnqueueRetreat());
							}), 1);
						}
						st.state = 1;
						st.at = frame;
					} else {
						st.state = 2;
					}
				} else if ((st.state == 1) && (frame - st.at > FRAMES_PER_SEC * 120)) {
					circuit->LOG("[STUCK START] ai=%d t=%d:%02d STILL STUCK after relocation", circuit->GetSkirmishAIId(),
							frame / 1800, frame % 1800 / 30);
					st.state = 2;
				}
			}
		}
		if (!BarbOffCT(circuit, "BARB_NO_COMM_ESCAPE")) {  // batch17o [COMM ESCAPE]
			SCommEscape& ce = commEscapes[circuit->GetSkirmishAIId()];
			const float R = BarbEnvF("BARB_ESCAPE_R", 1100.f);
			float foe = 0.f, foeMax = 0.f, own = 0.f, foeAir = 0.f;  // batch17o5a: foeAir = bombers/gunships
			AIFloat3 foeC(0.f, 0.f, 0.f);
			for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
				const CEnemyUnit* e = ekv.second;
				if (e->IsHidden() || !e->IsInRadarOrLOS()) continue;
				const CCircuitDef* ed = e->GetCircuitDef();
				if ((ed == nullptr) || !ed->IsMobile() || !ed->IsAttacker()
					|| (ed->IsAbleToFly() && (ed->IsRoleAA() || ed->IsBuilder() || ed->IsRoleScout()))) continue;  // batch17o5a
				const AIFloat3& ep = e->GetPos();
				if (ep.SqDistance2D(basePos) > SQUARE(R)) continue;
				const float ec = ed->IsRoleComm() ? std::min(e->GetCost(), 300.f) : std::max(e->GetCost(), 1.f);
				foe += ec;
				if (ed->IsAbleToFly()) {
					foeAir += ec;  // batch17o5a
				}
				foeMax = std::max(foeMax, ec);
				foeC.x += ep.x * ec;
				foeC.z += ep.z * ec;
			}
			for (const auto& ukv : circuit->GetTeamUnits()) {
				CCircuitUnit* u = ukv.second;
				CCircuitDef* d = u->GetCircuitDef();
				if ((d == nullptr) || !u->IsFinished() || d->IsRoleComm() || !d->IsAttacker() || d->IsAbleToFly()) continue;
				if (u->GetPos(frame).SqDistance2D(basePos) < SQUARE(R)) {
					own += d->GetCostM();
				}
			}
			const float minPow = BarbEnvF("BARB_ESCAPE_MIN", 1500.f);
			// batch17o3: a wounded commander also runs from a small raid that outweighs what is left at home
			float commHp = 1.f;
			AIFloat3 hurtPos = -RgtVector;
			for (int cid : commIds) {
				CCircuitUnit* cu = circuit->GetTeamUnit(cid);
				if ((cu != nullptr) && (cu->GetPos(frame).SqDistance2D(basePos) < SQUARE(R))) {
					const float hp = cu->GetHealthPercent();
					if (hp < commHp) {
						commHp = hp;
						hurtPos = cu->GetPos(frame);
					}
				}
			}
			// batch17o4: health 6s ago vs now -> fast loss means something (maybe unseen) is killing it
			const float hpOld = ce.hp[ce.hpI];
			ce.hp[ce.hpI] = commHp;
			ce.hpI = (ce.hpI + 1) % 3;
			const bool dropping = (hpOld - commHp >= BarbEnvF("BARB_ESCAPE_DROP", 0.08f));  // batch17o5a: was 0.1
			const float hurtHp = BarbEnvF("BARB_ESCAPE_HP", 0.75f);  // batch17o5a: was 0.6
			const bool bigHit = (foe >= std::max(minPow, 1.5f * own + 300.f)) && ((foeMax >= 500.f) || (foe >= 2.f * minPow));
			const bool hurtHit = (commHp < hurtHp) && ((foe >= std::max(300.f, 1.2f * own)) || dropping);  // batch17o4
			const bool overrun = (frame > FRAMES_PER_SEC * 60 * 6) && (bigHit || hurtHit);
			if (overrun) {
				if (foe >= 1.f) {
					foeC.x /= foe;
					foeC.z /= foe;
				} else {  // batch17o4: attackers unseen -> get away from where it is being hit
					foeC = geom::is_valid(hurtPos) ? hurtPos : basePos;
				}
				foeC.y = basePos.y;
				const bool fresh = (frame > ce.until);
				ce.until = frame + FRAMES_PER_SEC * 30;
				ce.avoidPos = foeC;  // batch17o6 [COMM AVOID] attackers' centre, or where it was hit if unseen
				ce.avoidUntil = frame + FRAMES_PER_SEC * (30 + (int)BarbEnvF("BARB_COMM_AVOID_S", 120.f));
				if (fresh) {
					ce.started = frame;
				}
				// candidates: own buildings and army away from the attackers; lowest builder threat wins, then closest
				CThreatMap* threatMap = circuit->GetThreatMap();
				CCircuitUnit* anchorU = (s.anchor >= 0) ? circuit->GetTeamUnit(s.anchor) : nullptr;
				const AIFloat3 from = (anchorU != nullptr) ? anchorU->GetPos(frame) : basePos;
				const float away = BarbEnvF("BARB_ESCAPE_AWAY", 1800.f);
				float best = std::numeric_limits<float>::max();
				AIFloat3 bestPos = -RgtVector;
				const bool lavaMap = circuit->GetTerrainManager()->IsWaterAVoid();  // batch17L [LAVA] water is lava (or void)
				int lavaSkip = 0;
				auto consider = [&](AIFloat3 p, float bonus) {
					CTerrainManager::CorrectPosition(p);
					if (lavaMap && (circuit->GetMap()->GetElevationAt(p.x, p.z) < 8.f)) {  // batch17L: never escape into lava
						++lavaSkip;
						return;
					}
					if (p.SqDistance2D(foeC) < SQUARE(away)) return;
					const float d = p.distance2D(from);
					if (d > 6000.f) return;
					const float thr = std::max(0.f, threatMap->GetBuilderThreatAt(p));
					const float score = thr * 10.f + d * 0.001f - bonus;
					if (score < best) {
						best = score;
						bestPos = p;
					}
				};
				int seen = 0;
				for (const auto& ukv : circuit->GetTeamUnits()) {
					CCircuitUnit* u = ukv.second;
					CCircuitDef* d = u->GetCircuitDef();
					if ((d == nullptr) || !u->IsFinished() || d->IsRoleComm() || d->IsAbleToFly()) continue;
					if ((++seen % 3) != 0) continue;  // sample: bounded CPU
					const bool vsAir = (foe > 0.f) && (foeAir > 0.5f * foe);  // batch17o5a: against bombers run to AA cover
					consider(u->GetPos(frame), ((d->IsMobile() && d->IsAttacker()) ? 0.5f : 0.f) + ((vsAir && d->IsRoleAA()) ? 1.5f : 0.f));
				}
				const float ang0 = atan2f(from.z - foeC.z, from.x - foeC.x);
				for (int k = 0; k < 8; ++k) {
					const float a = ang0 + 0.785398f * (float)k;
					consider(AIFloat3(from.x + 2000.f * cosf(a), from.y, from.z + 2000.f * sinf(a)), 0.f);
				}
				if (geom::is_valid(bestPos)) {
					ce.pos = bestPos;
				}
				if (fresh || (frame - ce.lastLog > FRAMES_PER_SEC * 10)) {
					ce.lastLog = frame;
					circuit->LOG("[COMM ESCAPE] ai=%d t=%d:%02d %s why=%s hp=%.2f foe=%.0f air=%.0f foeMax=%.0f own=%.0f to=(%.0f,%.0f) dist=%.0f lavaSkip=%d",
							circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, fresh ? "START" : "hold",
							bigHit ? "big" : ((foe >= 1.f) ? "hurt" : "unseen"), commHp, foe, foeAir, foeMax, own, ce.pos.x, ce.pos.z, geom::is_valid(ce.pos) ? ce.pos.distance2D(from) : -1.f, lavaSkip);
				}
				if (geom::is_valid(ce.pos)) {
					for (int cid : commIds) {
						CCircuitUnit* cu = circuit->GetTeamUnit(cid);
						if ((cu == nullptr) || (cu->GetTask() == nullptr) || (cu->GetTask()->GetType() == IUnitTask::Type::RETREAT)
							|| (cu->GetPos(frame).SqDistance2D(ce.pos) < SQUARE(600.f)))
						{
							continue;
						}
						IUnitTask* oldTask = cu->GetTask();
						circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([circuit, cid, oldTask]() {
							CCircuitUnit* unit = circuit->GetTeamUnit(cid);
							if ((unit == nullptr) || (unit->GetTask() != oldTask)) {
								return;
							}
							CBuilderManager* builderMgr = circuit->GetBuilderManager();
							CRetreatTask* task = builderMgr->EnqueueRetreat();
							builderMgr->AssignTask(unit, task);
						}), 1);
					}
				}
			} else if ((ce.started >= 0) && (frame > ce.until)) {
				circuit->LOG("[COMM ESCAPE] ai=%d t=%d:%02d END after=%ds", circuit->GetSkirmishAIId(), frame / 1800,
						frame % 1800 / 30, (frame - ce.started) / FRAMES_PER_SEC);
				ce.started = -1;
			}
		}
		if (!BarbOffCT(circuit, "BARB_NO_COMM_AWAY")) {  // batch17o6 [COMM AWAY] hurt away from base -> home to heal
			struct SAway {
				float hp[3] = {1.f, 1.f, 1.f};
				int i = 0;
			};
			static std::map<int, SAway> aways;  // commander id -> health 2s, 4s, 6s ago
			const float awayR = BarbEnvF("BARB_ESCAPE_R", 1100.f);
			for (int cid : commIds) {
				CCircuitUnit* cu = circuit->GetTeamUnit(cid);
				if (cu == nullptr) {
					continue;
				}
				SAway& a = aways[cid];
				const float hpNow = cu->GetHealthPercent();
				const float hpOld = a.hp[a.i];
				a.hp[a.i] = hpNow;
				a.i = (a.i + 1) % 3;
				const AIFloat3 cp = cu->GetPos(frame);
				if (cp.SqDistance2D(basePos) < SQUARE(awayR)) {
					continue;  // near base: the escape check above covers it
				}
				IUnitTask* ct = cu->GetTask();
				if ((ct == nullptr) || (ct->GetType() == IUnitTask::Type::RETREAT)) {
					continue;
				}
				const bool dropping = (hpOld - hpNow >= BarbEnvF("BARB_ESCAPE_DROP", 0.08f));
				const bool enemyHere = (circuit->GetInflMap()->GetEnemyInflAt(cp) > INFL_EPS);
				if (!((hpNow < BarbEnvF("BARB_ESCAPE_HP", 0.75f)) && (dropping || enemyHere))) {
					continue;
				}
				circuit->LOG("[COMM ESCAPE] ai=%d t=%d:%02d START why=away hp=%.2f dropping=%d enemyHere=%d dist=%.0f",
						circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, hpNow, dropping ? 1 : 0, enemyHere ? 1 : 0,
						cp.distance2D(basePos));
				IUnitTask* oldTask = ct;
				circuit->GetScheduler()->RunJobAfter(CScheduler::GameJob([circuit, cid, oldTask]() {
					CCircuitUnit* unit = circuit->GetTeamUnit(cid);
					if ((unit == nullptr) || (unit->GetTask() != oldTask)) {
						return;
					}
					CBuilderManager* builderMgr = circuit->GetBuilderManager();
					builderMgr->AssignTask(unit, builderMgr->EnqueueRetreat());
				}), 1);
			}
		}
		if (!BarbOffCT(circuit, "BARB_NO_ENDGAME")) {  // batch17o [ENDGAME] known rivals (players with a known building)
			SEndgame& eg = endgames[circuit->GetSkirmishAIId()];
			std::set<int> rivalSet;
			for (const auto& ekv : circuit->GetMapManager()->GetHostileUnits()) {
				const CEnemyUnit* e = ekv.second;
				const CCircuitDef* ed = e->GetCircuitDef();
				if ((ed != nullptr) && !ed->IsMobile()) {
					rivalSet.insert(e->GetAllyTeam());
				}
			}
			eg.known = (int)rivalSet.size();
			eg.maxKnown = std::max(eg.maxKnown, eg.known);
			const float minuteNow = frame / (FRAMES_PER_SEC * 60.f);
			const float army = circuit->GetMilitaryManager()->GetArmyCost();
			const float foeArmy = std::max(1.f, circuit->GetEnemyManager()->GetEnemyMobileCost());
			int level = 0;
			// batch17o2: known=0 means we lost track, not that everyone died; and never ease off while losing
			if ((minuteNow >= 20.f) && (eg.known >= 1) && (eg.maxKnown - eg.known >= 2) && (army >= foeArmy)) {
				level = ((eg.known <= 1) && (army >= 1.5f * foeArmy)) ? 2 : (eg.known <= 2) ? 1 : 0;  // batch17o5a: lvl2 needs 1.5x
			}
			if ((minuteNow >= 25.f) && (army >= 3000.f) && (army >= 2.5f * foeArmy)) {
				level = std::max(level, 1);
			}
			if (level >= eg.level) {
				eg.lowSince = -1;
			} else if (eg.lowSince < 0) {
				eg.lowSince = frame;
			}
			if ((level < eg.level) && (frame - eg.lowSince < FRAMES_PER_SEC * 60)) {
				level = eg.level;  // batch17o2: hold the level for 60s before dropping (no flapping)
			}
			if (level != eg.level) {
				circuit->LOG("[ENDGAME LOG] ai=%d t=%d:%02d level %d->%d known=%d maxKnown=%d army=%.0f foeArmy=%.0f",
						circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, eg.level, level, eg.known, eg.maxKnown,
						army, foeArmy);
				eg.level = level;
			}
		}
		{  // [HOME RESERVE]
			SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
			h.exposed = exposed;
			h.defCost = defCost;
			if ((pressure >= h.peakPressure) || (frame - h.peakFrame > FRAMES_PER_SEC * 120)) {
				h.peakPressure = pressure;
				h.peakFrame = frame;
			}
			const float army = circuit->GetMilitaryManager()->GetArmyCost();
			if ((army >= h.armyPeak) || (frame - h.armyPeakFrame > FRAMES_PER_SEC * 180)) {
				h.armyPeak = army;
				h.armyPeakFrame = frame;
			}
			// [ECO RECOVER] [ECO TRIGGER] recovering = we lost extractors: 2+ below the most we had in the last 4 min
			// (1+ when we had 4 or fewer); ends when they are all back (or the peak ages out). Counts, not income:
			// income spikes from reclaim made every AI start "recovery" at minute 2-3.
			int mexes = 0;
			for (const auto& mkv : circuit->GetTeamUnits()) {
				CCircuitUnit* mu = mkv.second;
				CCircuitDef* md = mu->GetCircuitDef();
				if ((md != nullptr) && mu->IsFinished() && (md->GetExtractsM() > 0.f)) {
					++mexes;
				}
			}
			h.mexes = (float)mexes;
			if ((h.mexes >= h.mexPeak) || (frame - h.mexPeakFrame > FRAMES_PER_SEC * 240)) {
				h.mexPeak = h.mexes;
				h.mexPeakFrame = frame;
			}
			const float lostMex = h.mexPeak - h.mexes;
			if (!h.recovering && ((lostMex >= 2.f) || ((lostMex >= 1.f) && (h.mexPeak <= 4.f)))) {
				h.recovering = true;
			} else if (h.recovering && (lostMex <= 0.f)) {
				h.recovering = false;
			}
		}
	}
	if (unit == nullptr) {  // [HOME RESERVE] state refresh only
		return s.radius;
	}
	const bool isAnchor = (s.anchor < 0) || (unit->GetId() == s.anchor);
	return isAnchor ? s.radius : std::min(3500.f, s.radius * 2.f);
}

// [HOME RESERVE] Army value that should stay home:
//  - floor: an early-game share (exposed 40%, else 20%) that fades to 10%/5% as the economy develops
//    (8 -> 25 metal/s; game time backstop: fully faded by minute 15)
//  - rebuild: army fell below half its 3-min peak, or what hit the base was bigger than our army -> 60%
//  - threat: 1.2x the strongest enemy force seen near base in the last 2 min
//  - porc: half the value of our finished defenses near base covers part of it
//  target = max(floor - porc, threat - porc), never above 60% of the army (porc is not discounted from the rebuild floor)
CCombatTask::SHomeReserve CCombatTask::GetHomeReserve(CCircuitAI* circuit)
{
	GetCommSafeRadius(circuit, nullptr);  // refreshes the per-AI state (every 2s)
	const SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
	const int frame = circuit->GetLastFrame();
	SHomeReserve r;
	r.exposed = h.exposed;
	r.army = circuit->GetMilitaryManager()->GetArmyCost();
	r.income = circuit->GetEconomyManager()->GetAvgMetalIncome();
	const float minute = frame / (FRAMES_PER_SEC * 60.f);
	const float devEcon = std::max(0.f, std::min(1.f, (r.income - 8.f) / 17.f));
	const float devTime = std::max(0.f, std::min(1.f, (minute - 4.f) / 11.f));
	r.dev = std::max(devEcon, devTime);
	const float early = h.exposed ? ((minute < 8.f) ? 0.6f : 0.4f) : 0.2f;  // [SURVIVAL FIRST] 60% home until minute 8
	const float late = h.exposed ? 0.1f : 0.05f;
	r.floorShare = early + (late - early) * r.dev;
	const bool recentHit = (frame - h.peakFrame <= FRAMES_PER_SEC * 120);
	r.rebuild = ((h.armyPeak > 400.f) && (r.army < 0.5f * h.armyPeak))
			|| (recentHit && (h.peakPressure > 150.f) && (h.peakPressure > r.army));
	if (r.rebuild) {
		r.floorShare = 0.6f;
	}
	r.threat = recentHit ? 1.2f * h.peakPressure : 0.f;
	r.porc = 0.5f * h.defCost;
	// batch17o [ENDGAME] (17p) few rivals left / far stronger army: keep less at home (a real hit on base still counts)
	const int egLevel = BarbEndgameLevel(circuit);
	float capShare = 0.6f;
	if (egLevel > 0) {
		r.floorShare *= (egLevel >= 2) ? 0.25f : 0.5f;
		if (!recentHit) {
			capShare = (egLevel >= 2) ? 0.25f : 0.4f;
		}
	}
	const float floorCost = r.floorShare * r.army - (r.rebuild ? 0.f : r.porc);
	r.target = std::max(0.f, std::min(capShare * r.army, std::max(floorCost, r.threat - r.porc)));
	return r;
}

float CCombatTask::GetEcoRecoverRadius(CCircuitAI* circuit)  // [ECO RECOVER]
{
	GetCommSafeRadius(circuit, nullptr);  // refreshes the per-AI state (every 2s)
	const SHomeState& h = homeStates[circuit->GetSkirmishAIId()];
	if (!h.recovering || (h.mexPeak <= 0.f)) {
		return -1.f;
	}
	// 1200 with half the extractors (or fewer) left, ramping to 3000 as they come back
	const float frac = std::max(0.f, std::min(1.f, (h.mexes / h.mexPeak - 0.5f) / 0.5f));
	return 1200.f + 1800.f * frac;
}

bool CCombatTask::IsCommLeashed(CCircuitAI* circuit, CCircuitUnit* unit, CEnemyInfo* target)
{
	if ((target == nullptr) || !unit->GetCircuitDef()->IsRoleComm()) {
		return false;
	}
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	if (target->GetPos().SqDistance2D(basePos) <= SQUARE(GetCommSafeRadius(circuit, unit))) {  // [SAFE RADIUS] was COMM_LEASH
		return false;
	}
	return true;
}

} // namespace circuit
