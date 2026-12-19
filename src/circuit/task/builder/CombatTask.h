/*
 * MilitaryTask.h
 *
 *  Created on: Apr 10, 2020
 *      Author: rlcevg
 */

#ifndef SRC_CIRCUIT_TASK_BUILDER_COMBATTASK_H_
#define SRC_CIRCUIT_TASK_BUILDER_COMBATTASK_H_

#include "task/fighter/FighterTask.h"

namespace circuit {

class CCircuitAI;  // [COMM LEASH]

class CCombatTask final: public IFighterTask {
public:
	CCombatTask(ITaskModule* mgr, float powerMod);
	virtual ~CCombatTask();

	virtual void RemoveAssignee(CCircuitUnit* unit) override;

	virtual void Start(CCircuitUnit* unit) override;
	virtual void Update() override;

	// [COMM LEASH] The commander defends home: it won't start or continue a fight whose target is
	// outside its safe radius around our base. Other builders are unchanged.
	static bool IsCommLeashed(CCircuitAI* circuit, CCircuitUnit* unit, CEnemyInfo* target);
	// [SAFE RADIUS] Live per-AI radius around base for the commander's fights and build jobs.
	// The anchor commander (closest to base) gets it; extra commanders get double.
	static float GetCommSafeRadius(CCircuitAI* circuit, CCircuitUnit* unit);
	static bool IsCommQuiet(CCircuitAI* circuit);  // batch18d: no armed pressure at home for 2+ min
	static float GetCommMexRadius(CCircuitAI* circuit);  // batch18d: 0 = off
	static float GetHomeGroundRadius(CCircuitAI* circuit);  // batch18k [HOME GROUND]: 0 = off
	static bool IsHomeGround(CCircuitAI* circuit, const springai::AIFloat3& pos, bool withMobile = false);  // batch18k(2): behind base, away from known enemy buildings


	// [HOME RESERVE] How much army value should stay home right now, and why
	struct SHomeReserve {
		float target = 0.f, floorShare = 0.f, threat = 0.f, porc = 0.f, army = 0.f, income = 0.f, dev = 0.f;
		bool exposed = false, rebuild = false;
	};
	static SHomeReserve GetHomeReserve(CCircuitAI* circuit);
	// [ECO RECOVER] After losing extractors: how far from base new/lost extractors may be (re)built,
	// nearest to base first. Starts at 1200 and ramps out as they come back. <0: not recovering.
	static float GetEcoRecoverRadius(CCircuitAI* circuit);

private:
	void Execute(CCircuitUnit* unit);
	CEnemyInfo* FindTarget(CCircuitUnit* unit, const springai::AIFloat3& pos);
};

} // namespace circuit

#endif // SRC_CIRCUIT_TASK_BUILDER_COMBATTASK_H_
