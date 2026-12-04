/*
 * ProbeTask.h
 *
 *  [SIEGE] Send a few fast units, spread out, to look at a position (unseen artillery source).
 */

#ifndef SRC_CIRCUIT_TASK_FIGHTER_PROBETASK_H_
#define SRC_CIRCUIT_TASK_FIGHTER_PROBETASK_H_

#include "task/fighter/FighterTask.h"

#include <map>

namespace circuit {

class CProbeTask final: public IFighterTask {
public:
	CProbeTask(ITaskModule* mgr, const springai::AIFloat3& target, int deadline, float spreadRadius = 250.f);
	virtual ~CProbeTask();

	virtual bool CanAssignTo(CCircuitUnit* unit) const override;
	virtual void RemoveAssignee(CCircuitUnit* unit) override;

	virtual void Start(CCircuitUnit* unit) override;
	virtual void Update() override;

	void Delay(CCircuitUnit* unit, int startFrame) { delayed[unit] = startFrame; }  // call before AssignTask

private:
	void Order(CCircuitUnit* unit);

	int deadline;
	int spread;
	float spreadRadius;
	std::map<CCircuitUnit*, int> delayed;  // unit: frame to start (tank-and-dive)
};

} // namespace circuit

#endif // SRC_CIRCUIT_TASK_FIGHTER_PROBETASK_H_
