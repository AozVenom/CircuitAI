/*
 * OpponentHeatMap.h
 *
 *  Per-opponent spatial memory: where each enemy allyTeam's units have been
 *  seen (LOS or radar), and how recently. One fixed grid layer per ally,
 *  cell-aligned with CThreatMap. Decay is computed lazily at read time, so an
 *  update only touches cells with currently visible enemies - cost scales with
 *  visible enemy count, not map size or match length.
 *
 *  Stage A (first pass): main-thread update from CMapManager::EnqueueUpdate(),
 *  which CAllyTeam already staggers per AI instance. No double-buffering needed
 *  because both writes and reads happen on the main thread.
 */

#ifndef SRC_CIRCUIT_MAP_OPPONENTHEATMAP_H_
#define SRC_CIRCUIT_MAP_OPPONENTHEATMAP_H_

#include "unit/enemy/EnemyUnit.h"

#include <vector>

namespace circuit {

class CMapManager;

class COpponentHeatMap final {
public:
	COpponentHeatMap(CMapManager* manager);
	~COpponentHeatMap();

	void Update();

	// Last-seen strength of allyTeamId at pos, linearly decayed to 0 over
	// DECAY_WINDOW_FRAMES. Returns 0.f if never seen, expired, or unknown ally.
	float GetPresenceAt(int allyTeamId, const springai::AIFloat3& pos) const;
	// Raw frame of last mobile-unit sighting at pos, -1 if never seen (buildings live in the ghost layer).
	int GetLastSeenFrameAt(int allyTeamId, const springai::AIFloat3& pos) const;
	// Best guess at the owner of an unidentified (radar-only) contact at pos: the ally
	// with the most decayed presence within `radius` cells. -1 if nothing is known there.
	// outShare = that ally's fraction of all presence in the neighborhood (0..1 confidence).
	int GuessOwnerAt(const springai::AIFloat3& pos, float* outShare = nullptr, int radius = 2) const;
	// Opponent with a remembered building (ghost) closest to `from`, e.g. our base: the nearest
	// neighbor BARb has actually found. -1 if no enemy building is known. outDist = that distance.
	int GetFocusOpponent(const springai::AIFloat3& from, float* outDist = nullptr) const;
	// Exposure around `from` (e.g. our base): number of opponents with a known building within
	// rivalRadius, distance to the nearest known enemy building (-1 if none), and recent decayed
	// mobile enemy presence (summed cost) within pressureRadius.
	void GetExposure(const springai::AIFloat3& from, float rivalRadius, float pressureRadius,
	                 int* outRivals, float* outNearest, float* outPressure) const;

	static constexpr int DECAY_WINDOW_FRAMES = 30 * 60 * 4;  // ~4 min, tunable

private:
	struct SAllyLayer {
		std::vector<float> strength;
		std::vector<int> lastSeenFrame;
		std::vector<float> ghost;     // known buildings (BARb's ghost records), rebuilt each update, no decay
		std::vector<int> ghostCells;  // cells set in `ghost`, for cheap clearing
	};

	bool InitGrid();
	int CellIndex(const springai::AIFloat3& pos) const;
	float Decayed(float strength, int lastSeen, int now) const;
	float CellValue(const SAllyLayer& layer, int i, int now) const;  // decayed mobile + ghost
	SAllyLayer& GetLayer(int allyTeamId);

	CMapManager* manager;
	std::vector<SAllyLayer> layers;  // indexed by allyTeamId, created on first sighting
	int squareSize = 0;
	int width = 0;
	int height = 0;
	int lastDumpFrame = 0;
};

} // namespace circuit

#endif // SRC_CIRCUIT_MAP_OPPONENTHEATMAP_H_
