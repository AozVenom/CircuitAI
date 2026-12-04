/*
 * ProbeTask.cpp
 *
 *  [SIEGE] Send a few fast units, spread out, to look at a position (unseen artillery source).
 */

#include "task/fighter/ProbeTask.h"
#include "module/MilitaryManager.h"
#include "unit/CircuitUnit.h"
#include "CircuitAI.h"
#include "util/Utils.h"

#include <cmath>

namespace circuit {

using namespace springai;

CProbeTask::CProbeTask(ITaskModule* mgr, const AIFloat3& target, int deadline, float spreadRadius)
		: IFighterTask(mgr, FightType::SCOUT, 1.f)
		, deadline(deadline)
		, spread(0)
		, spreadRadius(spreadRadius)
{
	position = target;
}

CProbeTask::~CProbeTask()
{
}

bool CProbeTask::CanAssignTo(CCircuitUnit* unit) const
{
	return units.size() < 8;
}

void CProbeTask::RemoveAssignee(CCircuitUnit* unit)
{
	delayed.erase(unit);
	IFighterTask::RemoveAssignee(unit);
	if (units.empty()) {
		manager->AbortTask(this);
	}
}

void CProbeTask::Start(CCircuitUnit* unit)
{
	auto it = delayed.find(unit);
	if ((it != delayed.end()) && (manager->GetCircuit()->GetLastFrame() < it->second)) {
		TRY_UNIT(manager->GetCircuit(), unit,
			unit->CmdStop();
		)
		return;  // divers wait for the heavy to lead
	}
	Order(unit);
}

void CProbeTask::Order(CCircuitUnit* unit)
{
	// spread the probes 120 degrees apart around the target so one volley can't catch them all
	const float angle = spread++ * 2.0944f;
	const AIFloat3 pos(position.x + std::cos(angle) * spreadRadius, position.y, position.z + std::sin(angle) * spreadRadius);
	CCircuitAI* circuit = manager->GetCircuit();
	TRY_UNIT(circuit, unit,
		unit->CmdFightTo(pos, 0, deadline);
		unit->CmdWantedSpeed(NO_SPEED_LIMIT);
	)
}

void CProbeTask::Update()
{
	IFighterTask::Update();
	const int frame = manager->GetCircuit()->GetLastFrame();
	for (auto it = delayed.begin(); it != delayed.end(); ) {
		if (frame >= it->second) {
			CCircuitUnit* unit = it->first;
			it = delayed.erase(it);
			if (units.find(unit) != units.end()) {
				Order(unit);
			}
		} else {
			++it;
		}
	}
	if (frame >= deadline) {
		manager->DoneTask(this);  // probes go back to normal duty
	}
}

} // namespace circuit
