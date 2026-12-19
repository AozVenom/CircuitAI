/*
 * ConvertTask.cpp
 *
 *  Created on: Jun 21, 2021
 *      Author: rlcevg
 */

#include "task/builder/ConvertTask.h"
#include "module/TaskModule.h"
#include "module/EconomyManager.h"
#include "CircuitAI.h"
#include "util/Utils.h"
#include <cstdlib>  // batch18g2 [CONV EARLY] - REMOVE BEFORE UPSTREAM
#include <cstring>
#include <string>


namespace circuit {

using namespace springai;

CBConvertTask::CBConvertTask(ITaskModule* mgr, Priority priority,
							 CCircuitDef* buildDef, const AIFloat3& position,
							 SResource cost, float shake, int timeout)
		: IBuilderTask(mgr, priority, buildDef, position, Type::BUILDER, BuildType::CONVERT, cost, shake, timeout)
{
}

CBConvertTask::CBConvertTask(ITaskModule* mgr)
		: IBuilderTask(mgr, Type::BUILDER, BuildType::CONVERT)
{
}

CBConvertTask::~CBConvertTask()
{
}

void CBConvertTask::Update()
{
	IBuilderTask::Update();
	if (isDead || (target != nullptr)) {
		return;
	}

	CEconomyManager* economyMgr = manager->GetCircuit()->GetEconomyManager();
	// [CONV EARLY] batch18g2: a converter costs 1 metal and only runs on spare energy, so an unstarted job is kept
	// unless energy is really short (the old rule cancelled it whenever stored energy fell below 55%)
	bool barbEarly = true;
	if (const char* v = getenv("BARB_NO_CONV_EARLY")) {
		const std::string list = std::string(",") + v + ",";
		barbEarly = (strncmp(v, "ai", 2) == 0)
				&& (list.find(",ai" + std::to_string(manager->GetCircuit()->GetSkirmishAIId()) + ",") == std::string::npos);
	}
	const char* barbCv = getenv("BARB_CONV_EARLY_CANCEL");  // batch18g4 setting
	const float barbCancel = (barbCv != nullptr) ? (float)atof(barbCv) : 0.05f;
	if (barbEarly ? (economyMgr->GetEnergyCur() < economyMgr->GetEnergyStore() * barbCancel)
  // batch18g3: bank nearly empty

				  : (economyMgr->GetEnergyCur() < economyMgr->GetEnergyStore() * 0.55f))
	{
		manager->AbortTask(this);
	}

}

} // namespace circuit
