/*
 * AttackTask.cpp
 *
 *  Created on: Jan 28, 2015
 *      Author: rlcevg
 */

#include "task/fighter/AttackTask.h"
#include "map/InfluenceMap.h"
#include "map/ThreatMap.h"
#include "module/MilitaryManager.h"
#include "setup/SetupManager.h"
#include "terrain/TerrainManager.h"
#include "terrain/path/PathFinder.h"
#include "terrain/path/QueryPathSingle.h"
#include "terrain/path/QueryPathMulti.h"
#include "unit/action/FightAction.h"
#include "Log.h"  // batch12 [WAVE LOST]
#include <map>  // batch12 [WAVE LOST]
#include "module/FactoryManager.h"  // batch17y2
#include "map/MapManager.h"  // batch17y4
#include "task/IdleTask.h"  // batch17y2
#include "unit/enemy/EnemyManager.h"  // batch17y2
#include <algorithm>  // batch17y2
#include <cmath>  // batch17y2
#include <cstdlib>  // batch17y2
#include <cstring>  // batch17y2
#include <limits>  // batch17y2
#include <set>  // batch17y2
#include <string>  // batch17y2
#include <vector>  // batch17y2

namespace {  // batch12 [WAVE LOST] - REMOVE BEFORE UPSTREAM
struct SBarbFT { int groups = 0, power = 0, reach = 0, hidden = 0, fast = 0; };
SBarbFT barbFT;
}
#include "unit/action/MoveAction.h"
#include "unit/action/SupportAction.h"
#include "unit/enemy/EnemyUnit.h"
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "util/Utils.h"

#include "spring/SpringMap.h"

#include "AISCommands.h"

namespace circuit {

using namespace springai;

// ---------------- batch17y2 [WAVE] commit / fall back together / hold / escort / focus - test logs: REMOVE BEFORE UPSTREAM
static bool BarbWaveOff(const CCircuitAI* c, const char* name)  // set = off; "ai3,ai5" = off for those AIs
{
	const char* v = getenv(name);
	if (v == nullptr) {
		return false;
	}
	if (strncmp(v, "ai", 2) != 0) {
		return true;
	}
	return (std::string(",") + v + ",").find(",ai" + std::to_string(c->GetSkirmishAIId()) + ",") != std::string::npos;
}
static float BarbWaveEnv(const char* name, float def)
{
	const char* v = getenv(name);
	return (v != nullptr) ? (float)atof(v) : def;
}
enum { BW_TRAVEL = 0, BW_ENGAGED, BW_FALLBACK, BW_HOLD, BW_COMMIT };
static const char* BW_NAMES[] = {"travel", "engaged", "fallback", "hold", "commit"};
struct SBarbWave {
	CCircuitAI* c = nullptr;
	int id = 0;
	int state = BW_TRAVEL;
	int engageFrame = -1, stateFrame = 0, nextTick = 0, nextEval = 0, nextEscortOrder = 0;
	float engageMetal = 0.f, peakMetal = 0.f;
	int engageUnits = 0, peakUnits = 0;
	AIFloat3 targetPos = -RgtVector, holdPos = -RgtVector;
	int escort = -1;
	std::map<int, float> lastHp;
	float healed = 0.f;
	int fallbacks = 0, commits = 0, skipLone = 0, skipFast = 0;
	bool home = false, commitOn = true, escortOn = true;
};
static std::map<const void*, SBarbWave> barbWaves;
static int barbWaveSeq = 0;

float BarbWaveRetreatLine(const void* task, float def)  // FighterTask::OnUnitDamaged: retreat line for this task's units
{
	auto it = barbWaves.find(task);
	if ((it == barbWaves.end()) || !it->second.commitOn || (it->second.state == BW_TRAVEL)) {
		return def;
	}
	return std::min(def, BarbWaveEnv("BARB_WAVE_RETREAT", 0.2f));
}

static void BarbWaveFocusSkip(const void* task, bool lone)
{
	auto it = barbWaves.find(task);
	if (it != barbWaves.end()) {
		if (lone) {
			++it->second.skipLone;
		} else {
			++it->second.skipFast;
		}
	}
}

static std::string BarbDefName(CCircuitDef* d)
{
	return (d != nullptr) ? std::string(d->GetDef()->GetName()) : std::string("?");
}

static float BarbWaveMetal(CAttackTask* t, int* n, float* avgHp, AIFloat3* centre, float* slowest)
{
	float m = 0.f, hp = 0.f, sx = 0.f, sz = 0.f, slow = std::numeric_limits<float>::max();
	int k = 0, g = 0;
	CCircuitAI* c = t->GetManager()->GetCircuit();
	const int frame = c->GetLastFrame();
	for (CCircuitUnit* u : t->GetAssignees()) {
		CCircuitDef* d = u->GetCircuitDef();
		m += d->GetCostM();
		++k;
		if (d->IsPlane()) {
			continue;
		}
		hp += std::max(0.f, std::min(1.f, u->GetHealthPercent()));
		const AIFloat3& p = u->GetPos(frame);
		sx += p.x;
		sz += p.z;
		slow = std::min(slow, d->GetSpeed());
		++g;
	}
	if (n != nullptr) *n = k;
	if (avgHp != nullptr) *avgHp = (g > 0) ? hp / g : 1.f;
	if ((centre != nullptr) && (g > 0)) *centre = AIFloat3(sx / g, 0.f, sz / g);
	if (slowest != nullptr) *slowest = (g > 0) ? slow : 0.f;
	return m;
}

static bool BarbEscortListed(const std::string& name)
{
	const char* v = getenv("BARB_ESCORT_UNITS");
	const std::string list = std::string(",") + ((v != nullptr) ? v : "armrectr,cornecro,armfark,corfast,armconsul") + ",";
	return list.find("," + name + ",") != std::string::npos;
}
static bool BarbEscortType(CCircuitDef* d)
{
	if (!d->IsMobile() || d->IsRoleComm() || d->IsPlane() || !d->IsAbleToRepair()) {
		return false;
	}
	return BarbEscortListed(BarbDefName(d)) || !d->IsBuilder();  // listed, or repairs but builds nothing (rez bots)
}
static bool BarbIsEscortOfAny(int id)
{
	for (auto& kv : barbWaves) {
		if (kv.second.escort == id) {
			return true;
		}
	}
	return false;
}

static void BarbEscortRelease(SBarbWave& w, const char* why)
{
	if (w.escort < 0) {
		return;
	}
	CCircuitUnit* u = w.c->GetTeamUnit(w.escort);
	if ((u != nullptr) && (u->GetTask() != nullptr) && (u->GetTask()->GetType() == IUnitTask::Type::PLAYER)) {
		ITaskModule* mgr = u->GetTask()->GetManager();
		mgr->AssignTask(u, mgr->GetIdleTask());
	}
	const int frame = w.c->GetLastFrame();
	w.c->LOG("[WAVE ESCORT] ai=%d wave=%d t=%d:%02d released (%s)", w.c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, why);
	w.escort = -1;
}

static void BarbEscortUpkeep(SBarbWave& w, CAttackTask* t, const AIFloat3& centre, float slowest, int frame)
{
	CCircuitAI* c = w.c;
	if (w.escort >= 0) {
		CCircuitUnit* u = c->GetTeamUnit(w.escort);
		if ((u == nullptr) || (u->GetTask() == nullptr) || (u->GetTask()->GetType() != IUnitTask::Type::PLAYER)) {
			w.escort = -1;  // died or taken back
		} else if (u->GetHealthPercent() < 0.35f) {
			BarbEscortRelease(w, "escort hurt");
			return;
		}
	}
	if (w.escort < 0) {
		static std::map<int, int> nextPick, nextOrder;
		int& np = nextPick[c->GetSkirmishAIId()];
		if (frame < np) {
			return;
		}
		np = frame + FRAMES_PER_SEC * 10;
		CCircuitUnit* best = nullptr;
		float bestScore = std::numeric_limits<float>::max();
		bool anyType = false;
		for (auto& kv : c->GetTeamUnits()) {
			CCircuitUnit* u = kv.second;
			CCircuitDef* d = u->GetCircuitDef();
			if (!u->IsFinished() || !BarbEscortType(d)) {
				continue;
			}
			anyType = true;
			IUnitTask* ut = u->GetTask();
			if ((ut == nullptr) || (ut->GetType() == IUnitTask::Type::RETREAT) || (ut->GetType() == IUnitTask::Type::PLAYER)
				|| (u->GetHealthPercent() < 0.6f) || BarbIsEscortOfAny(u->GetId()))
			{
				continue;
			}
			if ((slowest > 0.f) && (d->GetSpeed() < 0.8f * slowest)) {
				continue;  // can't keep up
			}
			const float dist = u->GetPos(frame).distance2D(centre);
			if (dist > 4000.f) {
				continue;
			}
			const float score = dist / std::max(d->GetSpeed(), 1.f) - (d->IsBuilder() ? 0.f : 5.f);  // prefer pure repair/rez bots
			if (score < bestScore) {
				bestScore = score;
				best = u;
			}
		}
		if (best != nullptr) {
			best->GetTask()->GetManager()->AssignPlayerTask(best);
			w.escort = best->GetId();
			w.nextEscortOrder = 0;
			c->LOG("[WAVE ESCORT] ai=%d wave=%d t=%d:%02d assigned %s dist=%.0f", c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30,
					BarbDefName(best->GetCircuitDef()).c_str(), best->GetPos(frame).distance2D(centre));
		} else if (!anyType && (w.state != BW_TRAVEL)) {  // none on the map: order one
			int& no = nextOrder[c->GetSkirmishAIId()];
			if (frame >= no) {
				no = frame + FRAMES_PER_SEC * 180;
				CFactoryManager* fm = c->GetFactoryManager();
				CCircuitDef* pick = nullptr;
				CCircuitUnit* fac = nullptr;
				for (auto& kv : c->GetTeamUnits()) {
					CCircuitDef* fd = kv.second->GetCircuitDef();
					if (fd->IsMobile() || (fm->GetFactoryDef(fd) == nullptr) || kv.second->GetUnit()->IsBeingBuilt()) {
						continue;
					}
					for (CCircuitDef& d : c->GetCircuitDefs()) {
						if (!d.IsAvailable(frame) || !BarbEscortType(&d) || !fd->CanBuild(&d)) {
							continue;
						}
						if ((pick == nullptr) || (d.GetCostM() < pick->GetCostM())) {
							pick = &d;
							fac = kv.second;
						}
					}
				}
				if (pick != nullptr) {
					fm->Enqueue(TaskS::Recruit(CRecruitTask::RecruitType::BUILDPOWER, CRecruitTask::Priority::NOW, pick,
							fac->GetPos(frame), 64.f));
					c->LOG("[WAVE ESCORT] ai=%d wave=%d t=%d:%02d none on the map: ordered %s at %s", c->GetSkirmishAIId(), w.id,
							frame / 1800, frame % 1800 / 30, BarbDefName(pick).c_str(), BarbDefName(fac->GetCircuitDef()).c_str());
				}
			}
		}
		return;
	}
	if (frame < w.nextEscortOrder) {
		return;
	}
	w.nextEscortOrder = frame + FRAMES_PER_SEC * 5;
	CCircuitUnit* u = c->GetTeamUnit(w.escort);
	const AIFloat3& home = c->GetSetupManager()->GetBasePos();
	AIFloat3 p = geom::is_valid(w.holdPos) && ((w.state == BW_FALLBACK) || (w.state == BW_HOLD)) ? w.holdPos : centre;
	AIFloat3 dir = home - p;
	const float l = std::sqrt(dir.x * dir.x + dir.z * dir.z);
	if (l > 1.f) {
		p.x += dir.x / l * 220.f;
		p.z += dir.z / l * 220.f;
	}
	CTerrainManager::CorrectPosition(p);
	TRY_UNIT(c, u,
		u->CmdPatrolTo(p, UNIT_COMMAND_OPTION_RIGHT_MOUSE_KEY, frame + FRAMES_PER_SEC * 30);
		u->CmdWantedSpeed(NO_SPEED_LIMIT);
	)
}

static void BarbWaveGather(CAttackTask* t, const AIFloat3& p, int frame)
{
	for (CCircuitUnit* u : t->GetAssignees()) {
		if (u->GetTravelAct() != nullptr) {
			u->GetTravelAct()->StateWait();
		}
		u->Gather(p, frame + FRAMES_PER_SEC * 60);
	}
}

static SBarbWave& BarbWaveRec(CCircuitAI* c, CAttackTask* t)
{
	auto it = barbWaves.find(t);
	if (it == barbWaves.end()) {
		SBarbWave w;
		w.c = c;
		w.id = ++barbWaveSeq;
		w.commitOn = !BarbWaveOff(c, "BARB_NO_WAVE_COMMIT");
		w.escortOn = !BarbWaveOff(c, "BARB_NO_WAVE_ESCORT");
		static std::map<int, bool> cfgDone;
		if (!cfgDone[c->GetSkirmishAIId()]) {
			cfgDone[c->GetSkirmishAIId()] = true;
			c->LOG("[WAVE CFG] ai=%d commit=%d escort=%d focus=%d", c->GetSkirmishAIId(), w.commitOn ? 1 : 0, w.escortOn ? 1 : 0,
					BarbWaveOff(c, "BARB_NO_WAVE_FOCUS") ? 0 : 1);
		}
		it = barbWaves.emplace(t, w).first;
	}
	return it->second;
}

// batch17y3: strength of the enemy group defending pos (same scale as the wave's attack power), 0 = none within 1500
static float BarbWaveEnemyNear(CCircuitAI* c, const AIFloat3& pos)
{
	float defence = 0.f;  // batch17y4: every known armed enemy (turrets included) within 1000, in power units
	if (!BarbWaveOff(c, "BARB_NO_WAVE_DEFCOUNT")) {
		for (const auto& kv : c->GetMapManager()->GetHostileUnits()) {
			const CEnemyUnit* e = kv.second;
			CCircuitDef* d = e->GetCircuitDef();
			if ((d == nullptr) || e->IsDead() || !d->IsAttacker() || d->IsAbleToFly()) {
				continue;
			}
			if (d->IsMobile() && !e->IsInRadarOrLOS()) {
				continue;  // a remembered building counts, a mobile unit only while we see it
			}
			if (e->GetPos().SqDistance2D(pos) < SQUARE(1000.f)) {
				defence += d->GetPower();
			}
		}
	}
	float enemy = 0.f;
	float bestSq = SQUARE(1500.f);
	for (const CEnemyManager::SEnemyGroup& g : c->GetEnemyManager()->GetEnemyGroups()) {
		const float sq = g.pos.SqDistance2D(pos);
		if (sq < bestSq) {
			bestSq = sq;
			enemy = g.influence;
		}
	}
	return std::max(enemy, defence);  // batch17y4
}
float BarbWaveDefenceAt(CCircuitAI* c, const AIFloat3& pos)  // batch17A: for DefendTask [ATTACK DECIDE]
{
	return BarbWaveEnemyNear(c, pos);
}
// batch17y3: attack power of our other waves within 3500 of pos that aren't falling back / holding themselves
static float BarbWaveIncoming(CCircuitAI* c, CAttackTask* t, const AIFloat3& pos)
{
	const int frame = c->GetLastFrame();
	float incoming = 0.f;
	for (IFighterTask* o : c->GetMilitaryManager()->GetTasks(IFighterTask::FightType::ATTACK)) {
		if (o == t) {
			continue;
		}
		auto oi = barbWaves.find(o);
		if ((oi != barbWaves.end()) && ((oi->second.state == BW_FALLBACK) || (oi->second.state == BW_HOLD))) {
			continue;
		}
		CCircuitUnit* ol = static_cast<ISquadTask*>(o)->GetLeader();
		if ((ol != nullptr) && (ol->GetPos(frame).SqDistance2D(pos) < SQUARE(3500.f))) {
			incoming += o->GetAttackPower();
		}
	}
	return incoming;
}
// batch17y3 [WAVE KEEP] called by RemoveAssignee when the wave drops below BARb's minimum: true = keep it as a wave
static bool BarbWaveKeep(CAttackTask* t)
{
	auto it = barbWaves.find(t);
	if ((it == barbWaves.end()) || t->IsDead()) {
		return false;
	}
	SBarbWave& w = it->second;
	if (!w.commitOn || w.home || (w.state == BW_TRAVEL) || BarbWaveOff(w.c, "BARB_NO_WAVE_KEEP") || (t->GetAssignees().size() < 2)
		|| !geom::is_valid(w.holdPos))
	{
		return false;
	}
	if ((w.state == BW_COMMIT) && !BarbWaveOff(w.c, "BARB_NO_WAVE_MASS")) {
		return true;  // batch17y4: full send = accept the outcome; stay a wave, no second fall back
	}
	if ((w.state == BW_ENGAGED) || (w.state == BW_COMMIT)) {
		const int frame = w.c->GetLastFrame();
		w.state = BW_FALLBACK;
		w.stateFrame = frame;
		++w.fallbacks;
		BarbWaveGather(t, w.holdPos, frame);
		int n = 0;
		float hp = 1.f;
		const float metal = BarbWaveMetal(t, &n, &hp, nullptr, nullptr);
		w.c->LOG("[WAVE FALLBACK] ai=%d wave=%d t=%d:%02d lost=%.0f%% units=%d avgHp=%.2f hold=(%.0f,%.0f) reason=weak",
				w.c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30,
				(w.engageMetal > 0.f) ? 100.f * (1.f - metal / w.engageMetal) : 0.f, n, hp, w.holdPos.x, w.holdPos.z);
	}
	return true;
}

static bool BarbWaveEngage(CCircuitAI* c, CAttackTask* t, int frame)  // batch17y3: true = held back (don't attack)
{
	SBarbWave& w = BarbWaveRec(c, t);
	if (w.state != BW_TRAVEL) {
		return false;
	}
	int n = 0;
	float hp = 1.f, slow = 0.f;
	AIFloat3 centre = t->GetPosition();
	w.engageMetal = BarbWaveMetal(t, &n, &hp, &centre, &slow);
	if (n < 4) {
		return false;  // small groups behave as before
	}
	w.state = BW_ENGAGED;
	w.stateFrame = w.engageFrame = frame;
	w.engageUnits = n;
	w.targetPos = t->GetPosition();
	CCircuitUnit* leader = t->GetLeader();
	AIFloat3 from = (leader != nullptr) ? leader->GetPos(frame) : centre;
	AIFloat3 dir = c->GetSetupManager()->GetBasePos() - from;
	const float l = std::sqrt(dir.x * dir.x + dir.z * dir.z);
	w.holdPos = from;
	if (l > 1.f) {
		w.holdPos.x += dir.x / l * std::min(600.f, l * 0.5f);
		w.holdPos.z += dir.z / l * std::min(600.f, l * 0.5f);
	}
	CTerrainManager::CorrectPosition(w.holdPos);
	CCircuitUnit* esc = (w.escort >= 0) ? c->GetTeamUnit(w.escort) : nullptr;
	c->LOG("[WAVE ENGAGE] ai=%d wave=%d t=%d:%02d units=%d metal=%.0f avgHp=%.2f target=(%.0f,%.0f) dist=%.0f escort=%s commit=%d",
			c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, n, w.engageMetal, hp, w.targetPos.x, w.targetPos.z,
			from.distance2D(w.targetPos), (esc != nullptr) ? BarbDefName(esc->GetCircuitDef()).c_str() : "none", w.commitOn ? 1 : 0);
	// batch17y3 [WAVE GATE] too weak for what defends the target: wait for reinforcements instead of going in
	if (w.commitOn && !BarbWaveOff(c, "BARB_NO_WAVE_GATE")) {
		const float enemy0 = BarbWaveEnemyNear(c, w.targetPos);
		const float inc0 = BarbWaveIncoming(c, t, w.holdPos);
		const float r0 = (enemy0 > 0.f) ? (t->GetAttackPower() + inc0) / enemy0 : 99.f;
		if (r0 < BarbWaveEnv("BARB_WAVE_GATE", 0.7f)) {
			w.state = BW_FALLBACK;
			w.stateFrame = frame;
			BarbWaveGather(t, w.holdPos, frame);
			c->LOG("[WAVE GATE] ai=%d wave=%d t=%d:%02d hold for reinforcements: own=%.0f incoming=%.0f enemy=%.0f ratio=%.2f units=%d",
					c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, t->GetAttackPower(), inc0, enemy0, r0, n);
			return true;
		}
	}
	return false;
}

static void BarbWaveEnd(CAttackTask* t)
{
	auto it = barbWaves.find(t);
	if (it == barbWaves.end()) {
		return;
	}
	SBarbWave& w = it->second;
	if (w.escort >= 0) {
		BarbEscortRelease(w, "wave ended");
	}
	if (w.engageFrame >= 0) {
		const int frame = w.c->GetLastFrame();
		w.c->LOG("[WAVE RESULT] ai=%d wave=%d t=%d:%02d engagedAt=%d:%02d unitsNow=%d/%d metal=%.0f->%.0f lost=%.0f%% fallbacks=%d commits=%d home=%d last=%s healed=%.0f skipLone=%d skipFast=%d commit=%d escort=%d",
				w.c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, w.engageFrame / 1800, w.engageFrame % 1800 / 30,
				w.peakUnits, w.engageUnits, w.engageMetal, w.peakMetal,
				(w.engageMetal > 0.f) ? 100.f * (1.f - w.peakMetal / w.engageMetal) : 0.f, w.fallbacks, w.commits, w.home ? 1 : 0, BW_NAMES[w.state],
				w.healed, w.skipLone, w.skipFast, w.commitOn ? 1 : 0, w.escortOn ? 1 : 0);
	}
	barbWaves.erase(it);
}

// returns 0 = carry on as normal, 1 = skip the rest of Update (wave is falling back / holding), 2 = abort the task (home)
static int BarbWaveStep(CCircuitAI* c, CAttackTask* t)
{
	SBarbWave& w = BarbWaveRec(c, t);
	const int frame = c->GetLastFrame();
	const bool controlling = (w.state == BW_FALLBACK) || (w.state == BW_HOLD);
	if (frame < w.nextTick) {
		return controlling ? 1 : 0;
	}
	w.nextTick = frame + FRAMES_PER_SEC;
	int n = 0;
	float hp = 1.f, slow = 0.f;
	AIFloat3 centre = t->GetPosition();
	const float metal = BarbWaveMetal(t, &n, &hp, &centre, &slow);
	if (w.engageFrame >= 0) {
		w.peakMetal = metal;  // (field reused: metal now, logged at the end)
		w.peakUnits = n;
	}
	// healing done while an escort is with us
	if (w.escort >= 0) {
		for (CCircuitUnit* u : t->GetAssignees()) {
			const float h = u->GetHealthPercent();
			auto li = w.lastHp.find(u->GetId());
			if ((li != w.lastHp.end()) && (h > li->second + 0.005f)) {
				w.healed += (h - li->second) * u->GetCircuitDef()->GetHealth();
			}
			w.lastHp[u->GetId()] = h;
		}
	}
	if (w.escortOn && (n >= 4) && ((w.state != BW_TRAVEL) || (centre.distance2D(t->GetPosition()) < 3500.f))) {
		BarbEscortUpkeep(w, t, centre, slow, frame);
	}
	if (((w.state == BW_ENGAGED) || (w.state == BW_COMMIT)) && (frame - w.stateFrame > FRAMES_PER_SEC * 60)
		&& (centre.distance2D(w.targetPos) > 2500.f))
	{
		w.state = BW_TRAVEL;  // moved on to somewhere else: re-arm for the next engagement
		w.stateFrame = frame;
	}
	if (!w.commitOn || (w.state == BW_TRAVEL) || (w.state == BW_COMMIT)) {
		return 0;
	}
	if (w.state == BW_ENGAGED) {
		const float lost = (w.engageMetal > 0.f) ? 1.f - metal / w.engageMetal : 0.f;
		bool barbFb;
		float barbRatio = -1.f;
		if (BarbWaveOff(c, "BARB_NO_WAVE_RATIO")) {  // 17y2 rule: own losses only
			barbFb = (lost >= BarbWaveEnv("BARB_WAVE_FALLBACK", 0.5f)) || ((hp < 0.45f) && (lost >= 0.2f));
		} else {  // batch17y3 [WAVE RATIO] balance of strength
			const float enemyNow = BarbWaveEnemyNear(c, w.targetPos);
			barbRatio = (enemyNow > 0.f) ? t->GetAttackPower() / enemyNow : 99.f;
			const bool winning = (barbRatio >= 1.5f);
			const bool losing = (barbRatio < BarbWaveEnv("BARB_WAVE_FB_RATIO", 1.0f));
			barbFb = (lost >= BarbWaveEnv("BARB_WAVE_FALLBACK_MAX", 0.7f))
					|| (!winning && losing && (lost >= 0.25f))
					|| (!winning && (hp < 0.45f) && (lost >= 0.2f));
		}
		if ((n >= 2) && barbFb) {
			w.state = BW_FALLBACK;
			w.stateFrame = frame;
			++w.fallbacks;
			BarbWaveGather(t, w.holdPos, frame);
			c->LOG("[WAVE FALLBACK] ai=%d wave=%d t=%d:%02d lost=%.0f%% units=%d avgHp=%.2f hold=(%.0f,%.0f) reason=%s ratio=%.2f",
					c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, lost * 100.f, n, hp, w.holdPos.x, w.holdPos.z,
					(barbRatio < 0.f) ? "losses" : "ratio", barbRatio);
			return 1;
		}
		return 0;
	}
	if (w.state == BW_FALLBACK) {
		if ((centre.distance2D(w.holdPos) < 450.f) || (frame - w.stateFrame > FRAMES_PER_SEC * 30)) {
			w.state = BW_HOLD;
			w.stateFrame = frame;
			w.nextEval = frame + FRAMES_PER_SEC * 5;
			c->LOG("[WAVE HOLD] ai=%d wave=%d t=%d:%02d units=%d avgHp=%.2f", c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, n, hp);
		} else if ((frame - w.stateFrame) % (FRAMES_PER_SEC * 5) < FRAMES_PER_SEC) {
			BarbWaveGather(t, w.holdPos, frame);
		}
		return 1;
	}
	// BW_HOLD
	if (frame < w.nextEval) {
		return 1;
	}
	w.nextEval = frame + FRAMES_PER_SEC * 5;
	BarbWaveGather(t, w.holdPos, frame);  // newcomers too
	const float enemy = BarbWaveEnemyNear(c, w.targetPos);  // batch17y4: turrets count
	float incoming = 0.f;
	for (IFighterTask* o : c->GetMilitaryManager()->GetTasks(IFighterTask::FightType::ATTACK)) {
		if (o == t) {
			continue;
		}
		auto oi = barbWaves.find(o);
		if ((oi != barbWaves.end()) && ((oi->second.state == BW_FALLBACK) || (oi->second.state == BW_HOLD))) {
			continue;
		}
		CCircuitUnit* ol = static_cast<ISquadTask*>(o)->GetLeader();
		if ((ol != nullptr) && (ol->GetPos(frame).SqDistance2D(w.holdPos) < SQUARE(3500.f))) {
			incoming += o->GetAttackPower();
		}
	}
	const float own = t->GetAttackPower();
	const float ratioNow = own / std::max(enemy, 1.f);
	const float ratioAll = (own + incoming) / std::max(enemy, 1.f);
	const float held = (frame - w.stateFrame) / (float)FRAMES_PER_SEC;
	const float healedLine = BarbWaveEnv("BARB_WAVE_HEALED", 0.7f);
	const float needRatio = BarbWaveEnv("BARB_WAVE_RATIO", 1.0f);
	const float holdMax = BarbWaveEnv("BARB_WAVE_HOLD_S", 90.f);
	const char* verdict = "WAIT";
	const bool massOn = !BarbWaveOff(c, "BARB_NO_WAVE_MASS");  // batch17y4
	const bool mass = !massOn || (n >= std::max(4, w.engageUnits / 2));
	if ((enemy <= 0.f) || (mass && (hp >= healedLine) && (ratioNow >= needRatio))) {
		verdict = "COMMIT";
	} else if (!mass && (incoming <= 0.f) && (held >= 20.f)) {
		verdict = "HOME";  // a remnant with nobody coming: rejoin home defence, it will be part of the next wave
	} else if (held >= holdMax) {
		verdict = (mass && (ratioAll >= 0.8f * needRatio) && (hp >= 0.5f)) ? "COMMIT" : "HOME";
	}
	static std::map<const void*, int> lastLog;
	int& ll = lastLog[t];
	if ((strcmp(verdict, "WAIT") != 0) || (frame - ll >= FRAMES_PER_SEC * 20)) {
		ll = frame;
		c->LOG("[WAVE DECIDE] ai=%d wave=%d t=%d:%02d %s avgHp=%.2f own=%.0f incoming=%.0f enemy=%.0f ratio=%.2f/%.2f held=%.0fs units=%d escort=%d",
				c->GetSkirmishAIId(), w.id, frame / 1800, frame % 1800 / 30, verdict, hp, own, incoming, enemy, ratioNow, ratioAll, held, n,
				(w.escort >= 0) ? 1 : 0);
	}
	if (strcmp(verdict, "COMMIT") == 0) {
		w.state = BW_COMMIT;  // full send: fight to the end, no second fall back
		w.stateFrame = frame;
		++w.commits;
		for (CCircuitUnit* u : t->GetAssignees()) {
			u->ForceUpdate(frame);  // re-path to the target now
		}
		return 0;
	}
	if (strcmp(verdict, "HOME") == 0) {
		w.home = true;
		BarbEscortRelease(w, "wave going home");
		const AIFloat3& base = c->GetSetupManager()->GetBasePos();
		BarbWaveGather(t, base, frame);  // go home together; the task ends and the units rejoin home defence
		return 2;
	}
	return 1;
}

using namespace terrain;

CAttackTask::CAttackTask(ITaskModule* mgr, float minPower, float powerMod)
		: ISquadTask(mgr, FightType::ATTACK, powerMod)
		, minPower(minPower)
{
	CCircuitAI* circuit = manager->GetCircuit();
	float x = rand() % circuit->GetTerrainManager()->GetTerrainWidth();
	float z = rand() % circuit->GetTerrainManager()->GetTerrainHeight();
	position = AIFloat3(x, circuit->GetMap()->GetElevationAt(x, z), z);
}

CAttackTask::~CAttackTask()
{
	BarbWaveEnd(this);  // batch17y2 [WAVE]
}

bool CAttackTask::CanAssignTo(CCircuitUnit* unit) const
{
	assert(leader != nullptr);

	float speedLeader = leader->GetCircuitDef()->GetSpeed();
	float speedUnit = unit->GetCircuitDef()->GetSpeed();
	if (speedLeader > speedUnit) {
		std::swap(speedLeader, speedUnit);
	}
	if (speedLeader * 1.5f < speedUnit) {
		return false;
	}

	const int frame = manager->GetCircuit()->GetLastFrame();
	if (leader->GetPos(frame).SqDistance2D(unit->GetPos(frame)) > SQUARE(1000.f)) {
		return false;
	}
	if ((leader->GetCircuitDef()->IsAbleToFly() && unit->GetCircuitDef()->IsAbleToFly())
		|| (leader->GetCircuitDef()->IsAmphibious() && unit->GetCircuitDef()->IsAmphibious())
		|| (leader->GetCircuitDef()->IsSurfer() && unit->GetCircuitDef()->IsSurfer())
		|| (leader->GetCircuitDef()->IsSubmarine() && unit->GetCircuitDef()->IsSubmarine())
		|| (leader->GetCircuitDef()->IsLander() && unit->GetCircuitDef()->IsLander())
		|| (leader->GetCircuitDef()->IsFloater() && unit->GetCircuitDef()->IsFloater()))
	{
		return true;
	}
	return false;
}

void CAttackTask::AssignTo(CCircuitUnit* unit)
{
	ISquadTask::AssignTo(unit);
	CCircuitDef* cdef = unit->GetCircuitDef();
	highestRange = std::max(highestRange, cdef->GetLosRadius());

	if (cdef->IsRoleSupport()) {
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

void CAttackTask::RemoveAssignee(CCircuitUnit* unit)
{
	ISquadTask::RemoveAssignee(unit);
	if ((leader != nullptr) && (attackPower < minPower) && BarbWaveKeep(this)) {
		// batch17y3 [WAVE KEEP] a beaten wave falls back together instead of dissolving into lone retreats
	} else if ((attackPower < minPower) || (leader == nullptr)) {
		manager->AbortTask(this);
	} else {
		highestRange = std::max(highestRange, leader->GetCircuitDef()->GetLosRadius());
	}
}

void CAttackTask::Start(CCircuitUnit* unit)
{
	if ((State::REGROUP == state) || (State::ENGAGE == state)) {
		return;
	}
	if (!pPath->posPath.empty()) {
		unit->GetTravelAct()->SetPath(pPath, lowestSpeed);
	}
}

void CAttackTask::Update()
{
	++updCount;

	/*
	 * Merge tasks if possible
	 */
	ISquadTask* task = GetMergeTask();
	if (task != nullptr) {
		task->Merge(this);
		units.clear();
		// TODO: Deal with cowards?
		manager->AbortTask(this);
		return;
	}
	{  // batch17y2 [WAVE] fall back together / hold for reinforcements / decide
		const int barbW = BarbWaveStep(manager->GetCircuit(), this);
		if (barbW == 2) {
			manager->AbortTask(this);
			return;
		}
		if (barbW == 1) {
			return;
		}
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
				unit->Gather(groupPos, frame);
			}
		}
		return;
	}

	CCircuitAI* circuit = manager->GetCircuit();
	const int frame = circuit->GetLastFrame();
	bool isExecute = (updCount % 4 == 2);
	if (!isExecute) {
		for (CCircuitUnit* unit : units) {
			isExecute |= unit->IsForceUpdate(frame);
		}
		if (!isExecute) {
			if (wasRegroup && !pPath->posPath.empty()) {
				ActivePath(lowestSpeed);
			}
			return;
		}
	} else {
		ISquadTask::Update();
		if (leader == nullptr) {  // task aborted
			return;
		}
	}

	const AIFloat3& startPos = leader->GetPos(frame);
//	if (circuit->GetInflMap()->GetInfluenceAt(startPos) < -INFL_EPS) {
//		SetTarget(nullptr);  // FIXME: back-forths group
//	} else {
		FindTarget();
//	}
	{  // batch12 [WAVE LOST] log when a group that had a target loses it - REMOVE BEFORE UPSTREAM
		static std::map<const void*, int> barbHad;
		int& had = barbHad[this];
		if (GetTarget() != nullptr) {
			had = 1;
		} else if (had == 1) {
			had = 0;
			if (units.size() >= 3) {
				float sum = 0.f;  // batch13b
				std::map<std::string, int> mix;
				for (CCircuitUnit* u : units) {
					sum += u->GetCircuitDef()->GetPower();
					mix[std::string(u->GetCircuitDef()->GetDef()->GetName())]++;
				}
				std::string mixs;
				for (auto& kv : mix) {
					mixs += kv.first + "x" + std::to_string(kv.second) + ",";
				}
				circuit->LOG("[WAVE LOST] ai=%d t=%d:%02d units=%d power=%.3f unitSum=%.3f distBase=%.0f groups=%d tooStrong=%d unreachable=%d hidden=%d tooFast=%d mix=%s",
						circuit->GetSkirmishAIId(), frame / 1800, frame % 1800 / 30, (int)units.size(), attackPower, sum,
						startPos.distance2D(circuit->GetSetupManager()->GetBasePos()), barbFT.groups, barbFT.power, barbFT.reach,
						barbFT.hidden, barbFT.fast, mixs.c_str());
			}
		}
	}

	state = State::ROAM;
	if (GetTarget() != nullptr) {
		const float slack = (circuit->GetInflMap()->GetAllyDefendInflAt(position) > INFL_EPS) ? 300.f : 100.f;
		if (position.SqDistance2D(startPos) < SQUARE(highestRange + slack)) {
			int xs, ys, xe, ye;
			circuit->GetPathfinder()->Pos2PathXY(startPos, &xs, &ys);
			circuit->GetPathfinder()->Pos2PathXY(position, &xe, &ye);
			if (GetHitTest()(int2(xs, ys), int2(xe, ye))) {
				state = State::ENGAGE;
				if (BarbWaveEngage(circuit, this, frame)) {  // batch17y2 [WAVE]; batch17y3 [WAVE GATE] held back
					return;
				}
				Attack(frame);
				return;
			}
		}
	}

	if (!IsQueryReady(leader)) {
		return;
	}

	if (GetTarget() == nullptr) {
		FallbackFrontPos();
		return;
	}

	const AIFloat3& endPos = position;
	CPathFinder* pathfinder = circuit->GetPathfinder();
	const float eps = pathfinder->GetSquareSize();
	const float pathRange = std::max(highestRange - eps, eps);

	std::shared_ptr<IPathQuery> query = pathfinder->CreatePathSingleQuery(
			leader, circuit->GetThreatMap(),
			startPos, endPos, pathRange, GetHitTest(),
			attackPower / circuit->GetMilitaryManager()->GetRangeUnitCountCompensatorScale());
	pathQueries[leader] = query;

	pathfinder->RunQuery(circuit->GetScheduler().get(), query, [this](const IPathQuery* query) {
		this->ApplyTargetPath(static_cast<const CQueryPathSingle*>(query));
	});
}

void CAttackTask::OnUnitIdle(CCircuitUnit* unit)
{
	ISquadTask::OnUnitIdle(unit);
	if (units.empty()) {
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

void CAttackTask::FindTarget()
{
	CCircuitAI* circuit = manager->GetCircuit();
	CMap* map = circuit->GetMap();
	CInfluenceMap* inflMap = circuit->GetInflMap();
	CTerrainManager* terrainMgr = circuit->GetTerrainManager();
	const AIFloat3& basePos = circuit->GetSetupManager()->GetBasePos();
	const AIFloat3& pos = leader->GetPos(circuit->GetLastFrame());
	SArea* area = leader->GetArea();
	CCircuitDef* cdef = leader->GetCircuitDef();
	const bool isAntiStatic = cdef->IsAttrAntiStat();
	const float maxSpeed = SQUARE(highestSpeed * 1.01f / FRAMES_PER_SEC);
	const float maxPower = attackPower * powerMod;
	const float weaponRange = cdef->GetMaxRange() * 0.9f;
	const int canTargetCat = cdef->GetTargetCategory();
	const int noChaseCat = cdef->GetNoChaseCategory();
	const bool barbFocus = !BarbWaveOff(circuit, "BARB_NO_WAVE_FOCUS");  // batch17y2 [WAVE FOCUS]
	const float barbHv = BarbWaveEnv("BARB_WAVE_HV", 350.f);
	const float barbSlowSq = SQUARE(lowestSpeed * 0.9f / FRAMES_PER_SEC);

	CEnemyInfo* bestTarget = nullptr;
	const float sqOBDist = pos.SqDistance2D(basePos);  // Own to Base distance
	float minSqDist = std::numeric_limits<float>::max();
	bool hasGoodTarget = false;

	SetTarget(nullptr);  // make adequate enemy->GetTasks().size()
	barbFT = SBarbFT();  // batch12 [WAVE LOST]
	const std::vector<CEnemyManager::SEnemyGroup>& groups = circuit->GetEnemyManager()->GetEnemyGroups();
	for (unsigned i = 0; i < groups.size(); ++i) {
		const CEnemyManager::SEnemyGroup& group = groups[i];
		++barbFT.groups;  // batch12 [WAVE LOST]
		const bool isOverpowered = maxPower * 0.125f > group.influence;
		if (hasGoodTarget && isOverpowered) {
			continue;
		}
		const float distBE = group.pos.distance2D(basePos);  // Base to Enemy distance
		const float scale = std::min(distBE / sqOBDist, 1.f);
		if (((maxPower <= group.influence * scale) && (inflMap->GetInfluenceAt(group.pos) < INFL_SAFE))
			|| !terrainMgr->CanMobileReachAt(area, group.pos, highestRange))
		{
			if ((maxPower <= group.influence * scale) && (inflMap->GetInfluenceAt(group.pos) < INFL_SAFE)) {  // batch12 [WAVE LOST]
				++barbFT.power;
			} else {
				++barbFT.reach;
			}
			continue;
		}

		for (const ICoreUnit::Id eId : group.units) {
			CEnemyInfo* enemy = circuit->GetEnemyInfo(eId);
			if ((enemy == nullptr) || enemy->IsHidden()/* || (enemy->GetTasks().size() > 2)*/) {
				++barbFT.hidden;  // batch12 [WAVE LOST]
				continue;
			}
			const AIFloat3& ePos = enemy->GetPos();
			const AIFloat3& eVel = enemy->GetVel();
			if ((eVel.SqLength2D() >= maxSpeed)/* && (eVel.dot2D(pos - ePos) < 0)*/) {  // speed and direction
				++barbFT.fast;  // batch12 [WAVE LOST]
				continue;
			}

			const float elevation = map->GetElevationAt(ePos.x, ePos.z);
			const bool IsInWater = cdef->IsPredictInWater(elevation);
			CCircuitDef* edef = enemy->GetCircuitDef();
			if (edef != nullptr) {
				if (((edef->GetCategory() & canTargetCat) == 0)
					|| ((edef->GetCategory() & noChaseCat) != 0)
					|| (isAntiStatic && edef->IsMobile())
					|| circuit->GetCircuitDef(edef->GetId())->IsIgnore()  // NOTE: groups are created by leader, ignore flags could be different
					|| (edef->IsAbleToFly() && !(IsInWater ? cdef->HasSubToAir() : cdef->HasSurfToAir())))  // notAA
				{
					continue;
				}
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
				if (barbFocus && edef->IsMobile() && !edef->IsRoleComm() && (edef->GetCostM() < barbHv)
					&& (pos.SqDistance2D(ePos) > SQUARE(highestRange + 150.f)))  // batch17y2 [WAVE FOCUS] no chasing bait
				{
					const bool lone = (group.units.size() <= 2) && (group.influence < 0.2f * maxPower);
					const bool fast = (eVel.SqLength2D() >= barbSlowSq) && (barbSlowSq > 0.f);
					if (lone || fast) {
						BarbWaveFocusSkip(this, lone);
						continue;
					}
				}
			} else {
				if (!(IsInWater ? cdef->HasSubToWater() : cdef->HasSurfToWater()) && (ePos.y < -SQUARE_SIZE * 5)) {  // notAW
					continue;
				}
			}

			const float sqOEDist = group.vagueMetric * pos.SqDistance2D(ePos) * scale;  // Own to Enemy distance
			if (minSqDist > sqOEDist) {
				minSqDist = sqOEDist;
				bestTarget = enemy;
				hasGoodTarget |= !isOverpowered;
			}
		}
	}

	if (bestTarget != nullptr) {
		SetTarget(bestTarget);
		position = GetTarget()->GetPos();
	}
	// Return: target, startPos=leader->pos, endPos=position
}

void CAttackTask::ApplyTargetPath(const CQueryPathSingle* query)
{
	pPath = query->GetPathInfo();

	if (!pPath->posPath.empty()) {
		ActivePath(lowestSpeed);
	} else {
		FallbackFrontPos();
	}
}

void CAttackTask::FallbackFrontPos()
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

void CAttackTask::ApplyFrontPos(const CQueryPathMulti* query)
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

void CAttackTask::FallbackBasePos()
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

void CAttackTask::ApplyBasePos(const CQueryPathSingle* query)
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

void CAttackTask::Fallback()
{
	// should never happen
	CCircuitAI* circuit = manager->GetCircuit();
	for (CCircuitUnit* unit : units) {
		if (unit->GetTravelAct()->GetState() == IAction::State::WAIT) {
			continue;
		}
		unit->GetTravelAct()->StateWait();
		TRY_UNIT(circuit, unit,
			unit->CmdStop();
		)
	}
}

} // namespace circuit
