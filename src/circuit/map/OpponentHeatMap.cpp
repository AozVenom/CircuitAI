/*
 * OpponentHeatMap.cpp
 */

#include "map/OpponentHeatMap.h"
#include "map/MapManager.h"
#include "map/ThreatMap.h"
#include "unit/CircuitDef.h"
#include "CircuitAI.h"

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <limits>

namespace circuit {

using namespace springai;

COpponentHeatMap::COpponentHeatMap(CMapManager* manager)
		: manager(manager)
{
}

COpponentHeatMap::~COpponentHeatMap()
{
}

bool COpponentHeatMap::InitGrid()
{
	if (width > 0) {
		return true;
	}
	// Reuse the threat map's grid so cells line up exactly with it
	CThreatMap* threatMap = manager->GetThreatMap();
	squareSize = threatMap->GetSquareSize();
	width = threatMap->GetThreatMapWidth();
	height = threatMap->GetThreatMapHeight();
	if ((squareSize <= 0) || (width <= 0) || (height <= 0)) {
		width = 0;  // not ready yet; retry next update
		return false;
	}
	return true;
}

int COpponentHeatMap::CellIndex(const AIFloat3& pos) const
{
	const int x = std::clamp(int(pos.x) / squareSize, 0, width - 1);
	const int z = std::clamp(int(pos.z) / squareSize, 0, height - 1);
	return z * width + x;
}

float COpponentHeatMap::Decayed(float strength, int lastSeen, int now) const
{
	if (lastSeen < 0) {
		return 0.f;
	}
	const int age = now - lastSeen;
	if (age >= DECAY_WINDOW_FRAMES) {
		return 0.f;
	}
	return strength * (1.f - float(age) / DECAY_WINDOW_FRAMES);
}

float COpponentHeatMap::CellValue(const SAllyLayer& layer, int i, int now) const
{
	return Decayed(layer.strength[i], layer.lastSeenFrame[i], now) + layer.ghost[i];
}

COpponentHeatMap::SAllyLayer& COpponentHeatMap::GetLayer(int allyTeamId)
{
	if (allyTeamId >= (int)layers.size()) {
		layers.resize(allyTeamId + 1);
	}
	SAllyLayer& layer = layers[allyTeamId];
	if (layer.strength.empty()) {
		layer.strength.assign(width * height, 0.f);
		layer.lastSeenFrame.assign(width * height, -1);
		layer.ghost.assign(width * height, 0.f);
	}
	return layer;
}

void COpponentHeatMap::Update()
{
	if (!InitGrid()) {
		return;
	}
	const int frame = manager->GetCircuit()->GetLastFrame();

	// Ghost layer: rebuilt each update from BARb's own enemy records. A building stays until
	// it's destroyed or BARb sees its spot empty (marked hidden) - like a human's radar ghost.
	for (SAllyLayer& layer : layers) {
		for (int i : layer.ghostCells) {
			layer.ghost[i] = 0.f;
		}
		layer.ghostCells.clear();
	}

	// Armed enemies live in hostileUnits; economy buildings, factories and builders in peaceUnits.
	for (const auto* units : {&manager->GetHostileUnits(), &manager->GetPeaceUnits()}) {
		for (const auto& kv : *units) {
			const CEnemyUnit* e = kv.second;
			const int ally = e->GetAllyTeam();
			// ally < 0 guards the same unattributable case as the *ByAlly threat maps
			if ((ally < 0) || e->IsHidden()) {
				continue;
			}
			const CCircuitDef* cdef = e->GetCircuitDef();
			const float s = std::max(e->GetCost(), 1.f);  // radar blips may have no cost
			if ((cdef != nullptr) && !cdef->IsMobile()) {
				SAllyLayer& layer = GetLayer(ally);
				const int idx = CellIndex(e->GetPos());
				if (layer.ghost[idx] <= 0.f) {
					layer.ghostCells.push_back(idx);
				}
				layer.ghost[idx] += s;
				continue;
			}
			if (!e->IsInRadarOrLOS()) {
				continue;
			}
			SAllyLayer& layer = GetLayer(ally);
			const int idx = CellIndex(e->GetPos());
			if (layer.lastSeenFrame[idx] == frame) {
				layer.strength[idx] += s;  // several units in one cell this update
			} else {
				layer.strength[idx] = s;
				layer.lastSeenFrame[idx] = frame;
			}
		}
	}

	if (frame - lastDumpFrame >= 300) {  // ~10s
		lastDumpFrame = frame;
	}
}

float COpponentHeatMap::GetPresenceAt(int allyTeamId, const AIFloat3& pos) const
{
	if ((width <= 0) || (allyTeamId < 0) || (allyTeamId >= (int)layers.size())) {
		return 0.f;
	}
	const SAllyLayer& layer = layers[allyTeamId];
	if (layer.strength.empty()) {
		return 0.f;
	}
	return CellValue(layer, CellIndex(pos), manager->GetCircuit()->GetLastFrame());
}

int COpponentHeatMap::GetLastSeenFrameAt(int allyTeamId, const AIFloat3& pos) const
{
	if ((width <= 0) || (allyTeamId < 0) || (allyTeamId >= (int)layers.size())) {
		return -1;
	}
	const SAllyLayer& layer = layers[allyTeamId];
	if (layer.lastSeenFrame.empty()) {
		return -1;
	}
	return layer.lastSeenFrame[CellIndex(pos)];
}

int COpponentHeatMap::GuessOwnerAt(const AIFloat3& pos, float* outShare, int radius) const
{
	if (outShare != nullptr) {
		*outShare = 0.f;
	}
	if (width <= 0) {
		return -1;
	}
	const int now = manager->GetCircuit()->GetLastFrame();
	const int cx = std::clamp(int(pos.x) / squareSize, 0, width - 1);
	const int cz = std::clamp(int(pos.z) / squareSize, 0, height - 1);
	const int x0 = std::max(cx - radius, 0), x1 = std::min(cx + radius, width - 1);
	const int z0 = std::max(cz - radius, 0), z1 = std::min(cz + radius, height - 1);
	int bestAlly = -1;
	float best = 0.f;
	float total = 0.f;
	for (size_t ally = 0; ally < layers.size(); ++ally) {
		const SAllyLayer& layer = layers[ally];
		if (layer.strength.empty()) {
			continue;
		}
		float sum = 0.f;
		for (int z = z0; z <= z1; ++z) {
			for (int x = x0; x <= x1; ++x) {
				sum += CellValue(layer, z * width + x, now);
			}
		}
		total += sum;
		if (sum > best) {
			best = sum;
			bestAlly = (int)ally;
		}
	}
	if ((outShare != nullptr) && (total > 0.f)) {
		*outShare = best / total;
	}
	return bestAlly;
}

int COpponentHeatMap::GetFocusOpponent(const AIFloat3& from, float* outDist) const
{
	int bestAlly = -1;
	float bestSq = std::numeric_limits<float>::max();
	for (size_t ally = 0; ally < layers.size(); ++ally) {
		for (int i : layers[ally].ghostCells) {
			const float dx = (i % width) * squareSize + squareSize * 0.5f - from.x;
			const float dz = (i / width) * squareSize + squareSize * 0.5f - from.z;
			const float sq = dx * dx + dz * dz;
			if (sq < bestSq) {
				bestSq = sq;
				bestAlly = (int)ally;
			}
		}
	}
	if (outDist != nullptr) {
		*outDist = (bestAlly >= 0) ? sqrtf(bestSq) : -1.f;
	}
	return bestAlly;
}

void COpponentHeatMap::GetExposure(const AIFloat3& from, float rivalRadius, float pressureRadius,
		int* outRivals, float* outNearest, float* outPressure) const
{
	int rivals = 0;
	float nearestSq = std::numeric_limits<float>::max();
	float pressure = 0.f;
	if (squareSize > 0) {
		const float rivalSq = rivalRadius * rivalRadius;
		const float pressSq = pressureRadius * pressureRadius;
		const int now = manager->GetCircuit()->GetLastFrame();
		const int r = (int)(pressureRadius / squareSize) + 1;
		const int cx = (int)(from.x / squareSize);
		const int cz = (int)(from.z / squareSize);
		for (size_t ally = 0; ally < layers.size(); ++ally) {
			const SAllyLayer& layer = layers[ally];
			bool isRival = false;
			for (int i : layer.ghostCells) {
				const float dx = (i % width) * squareSize + squareSize * 0.5f - from.x;
				const float dz = (i / width) * squareSize + squareSize * 0.5f - from.z;
				const float sq = dx * dx + dz * dz;
				nearestSq = std::min(nearestSq, sq);
				isRival = isRival || (sq < rivalSq);
			}
			if (isRival) {
				++rivals;
			}
			if (layer.strength.empty()) {
				continue;
			}
			for (int z = std::max(0, cz - r); z <= std::min(height - 1, cz + r); ++z) {
				for (int x = std::max(0, cx - r); x <= std::min(width - 1, cx + r); ++x) {
					const float dx = x * squareSize + squareSize * 0.5f - from.x;
					const float dz = z * squareSize + squareSize * 0.5f - from.z;
					if (dx * dx + dz * dz < pressSq) {
						const int i = z * width + x;
						pressure += Decayed(layer.strength[i], layer.lastSeenFrame[i], now);
					}
				}
			}
		}
	}
	if (outRivals != nullptr) *outRivals = rivals;
	if (outNearest != nullptr) *outNearest = (nearestSq < std::numeric_limits<float>::max()) ? sqrtf(nearestSq) : -1.f;
	if (outPressure != nullptr) *outPressure = pressure;
}

} // namespace circuit
