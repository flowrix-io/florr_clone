#pragma once
// Broad-phase collision and proximity queries. Each realm has its own grid.
// Most bodies move every tick, so the server rebuilds the grid and reuses
// the space from the last tick. Queries return each candidate once, even
// when a large body straddles several cells.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <cmath>

#include "shared/ecs/entity.h"
#include "shared/core/types.h"
#include "shared/game/constants.h"
#include "shared/game/realm.h"

namespace flix {

class Terrain;

class SpatialGrid {
  public:
    // Most petal and aggro queries fit in a handful of cells at this size.
    static constexpr double kDefaultCellSize = 600.0;

    // Only combat and spawn placement need to look up the original circles.
    // Movement and attraction already have the positions they need.
    enum class Storage { Circles, CandidatesOnly };
    // Set up the spatial index.
    // Time O(realms + rows), space O(rows).
    explicit SpatialGrid(double cellSize = kDefaultCellSize, Storage storage = Storage::Circles);

    /// Fit the grid to the loaded maps and discard any previous entries.
    /// Size the grid to fit the realms.
    /// Time O(realms + rows), space O(rows).
    void sizeToRealms(const Terrain& terrain);

    /// Start a fresh tick in constant time, keeping the pool for reuse.
    /// Start a new grid pass.
    /// Time O(1), space O(1) (amortized over epoch rollover).
    void clear();

    /// Include every cell the body touches so a hit on its edge still counts.
    /// Index a body in the cells it overlaps.
    /// Time O(cells + newSlots), space O(cells + newSlots) (amortized over buffer growth).
    void insert(Entity e, Realm realm, Vec2 position, double radius = 0.0);

    /// Candidates within `radius` of `center`, in one realm. `out` is cleared
    /// and refilled; hand back the same vector every tick and the query never
    /// allocates.
    /// Find nearby bodies.
    /// Time O(cells + entries), space O(hits) (amortized, counting the output).
    void query(Realm realm, Vec2 center, double radius, std::vector<Entity>& out) const;

    // Find bodies in a rectangular area.
    // Time O(cells + entries), space O(hits) (amortized, counting the output).
    void queryRect(Realm realm, Vec2 min, Vec2 max, std::vector<Entity>& out) const;
    // Find bodies in a rectangular area.
    // Time O(cells + entries), space O(hits) (amortized, counting the output).
    void queryRect(Realm realm, const Rect& area, std::vector<Entity>& out) const;

    /// Check the circles as they were when inserted. Split busy cells into
    /// smaller ones on demand so a projectile can skip most of the crowd.
    /// Without a unique circle per entity, fall back to query().
    /// Find bodies overlapping the query circle.
    /// Time O(cells + entries + splitWork), space O(hits + newRefs) (including lazy splits).
    void queryOverlapping(Realm realm, Vec2 center, double radius, std::vector<Entity>& out) const;

    /// Entities inserted since the last clear, across every realm. An entity
    /// spanning several cells counts once.
    /// Get the size of the spatial grid.
    /// Time O(1), space O(1).
    std::size_t size() const { return inserted_; }
    // Check whether the spatial grid is empty.
    // Time O(1), space O(1).
    bool empty() const { return inserted_ == 0; }

    struct FiledCircle {
        Vec2 position;
        double radius = 0;
    };

    /// The original circle is unavailable after a duplicate insert or when
    /// this grid only stores candidates.
    /// Look up the circle used to index the body.
    /// Time O(1), space O(1).
    const FiledCircle* filedCircle(Entity e) const {
        if (storage_ == Storage::CandidatesOnly || refiled_ || e == NULL_ENTITY) return nullptr;
        const std::uint32_t idx = entityIndex(e);
        if (idx >= filed_.size() || filed_[idx] != epoch_) return nullptr;
        return &filedCircles_[idx];
    }

    // Get the columns.
    // Time O(1), space O(1).
    int cols(Realm realm) const { return layer(realm).cols; }
    // Get the rows.
    // Time O(1), space O(1).
    int rows(Realm realm) const { return layer(realm).rows; }
    // Get the cell size.
    // Time O(1), space O(1).
    double cellSize() const { return cellSize_; }

    /// Count reserved entity slots so tests can check reuse across ticks.
    /// Count the entries reserved in pooled buckets.
    /// Time O(pooledBuckets), space O(1).
    std::size_t reservedEntries() const;

    /// Endless maps wrap when we look up a cell. Other maps clamp at the edge.
    /// Find the grid column for a world position.
    /// Time O(1), space O(1).
    int cellX(Realm realm, double x) const {
        const Layer& l = layer(realm);
        return l.wrap ? wrappedCell(std::floor(x * invCellSize_)) : cellIndex(x, invCellSize_, l.cols);
    }
    // Find the grid row for a world position.
    // Time O(1), space O(1).
    int cellY(Realm realm, double y) const {
        const Layer& l = layer(realm);
        return l.wrap ? wrappedCell(std::floor(y * invCellSize_)) : cellIndex(y, invCellSize_, l.rows);
    }

  private:
    /// Hard cap per axis. A caller asking for a one-unit cell over the whole
    /// world would otherwise ask for 3.6 billion buckets.
    static constexpr int kMaxAxisCells = 512;

    // Convert cell coordinates to a bucket index.
    // Time O(1), space O(1).
    static int cellIndex(double offset, double invCellSize, int axisCells);
    // Wrap the cell coordinate into range.
    // Time O(1), space O(1).
    static int wrappedCell(double cell);
    /// The cells `from`..`to` an extent covers on one axis, and where the first
    /// of them starts in the world. On a wrapped layer never a whole lap, which
    /// would visit a bucket twice.
    struct Walk {
        int from = 0;
        int to = 0;
        double corner = 0.0;
    };
    struct Layer;
    // Find the cells an extent covers on one axis.
    // Time O(1), space O(1).
    Walk walk(const Layer& layer, double lo, double hi, int axis) const;

    // A cell keeps only the index of its bucket. Allocate a row of indices
    // when the first body reaches it, even on the largest endless maps.
    struct Layer {
        int cols = 1;
        int rows = 1;
        bool wrap = false;
        std::uint32_t base = 0;
        std::vector<std::vector<std::uint32_t>> slots;

        // Resize the layer.
        // Time O(rows + oldRows), space O(rows) (row indices only).
        void resize(double span, double invCellSize);

        // Get the coordinate.
        // Time O(1), space O(1).
        int coordinate(int value, int limit) const {
            if (!wrap) return value;
            const int remainder = value % limit;
            return remainder < 0 ? remainder + limit : remainder;
        }

        // Get the key.
        // Time O(1), space O(1).
        std::uint32_t key(int x, int y) const {
            return base + static_cast<std::uint32_t>(y * cols + x);
        }

        /// An offset from a cell's corner, folded onto the lap the corner is
        /// on: on a wrapped layer a body filed a lap away sits in the same
        /// bucket at the same place in it.
        /// Check whether the two updates belong to the same lap.
        /// Time O(1), space O(1).
        double sameLap(double offset, double lapSpan) const {
            return wrap ? offset - lapSpan * std::round(offset / lapSpan) : offset;
        }
    };

    // Get the layer.
    // Time O(1), space O(1).
    Layer& layer(Realm realm) { return layers_[realmIndex(realm)]; }
    // Get the layer.
    // Time O(1), space O(1).
    const Layer& layer(Realm realm) const { return layers_[realmIndex(realm)]; }

    struct Bucket {
        std::vector<Entity> members;
        std::uint32_t key = 0;
        mutable std::uint32_t fineSlot = 0; // one-based, zero until the first overlap query
    };

    // Only the first used_ buckets belong to this tick. A stale slot may
    // point into that range, so also check the realm and cell in the key.
    std::vector<Bucket> buckets_;
    std::size_t used_ = 0;
    // Find a cell without allocating storage.
    // Time O(1), space O(1).
    const Bucket* findBucket(const Layer& layer, int cx, int cy) const;
    // Get or create a cell bucket.
    // Time O(1), space O(1) (amortized after row allocation).
    Bucket& getBucket(Layer& layer, int cx, int cy);

    Storage storage_;
    double cellSize_ = kDefaultCellSize;
    double invCellSize_ = 1.0 / kDefaultCellSize;
    std::array<Layer, kMaxRealms> layers_;
    std::uint32_t epoch_ = 1;
    std::size_t inserted_ = 0;

    /// Per-entity-index stamp, so a query can drop the duplicates that fat
    /// insertion creates without allocating a set. Keyed by entity INDEX
    /// rather than by handle: an index names at most one live entity, and the
    /// grid only ever holds live ones. Shared by every layer -- a query only
    /// ever walks one.
    ///
    /// Mutable because it is scratch space for a logically const read, which
    /// also means a single grid cannot be queried from two threads at once.
    mutable std::vector<std::uint32_t> stamp_;
    mutable std::uint32_t queryEpoch_ = 0;

    /// The epoch each entity INDEX was last filed in, and whether any entity
    /// has been filed twice this epoch. While none has, no bucket holds an
    /// entity twice, and a query that fits in one cell is that bucket as it
    /// stands -- copied whole, with no stamps to write. Most queries are: a
    /// body's reach is far smaller than a cell, and contact, separation and
    /// petal attraction ask one for every body in the world each tick.
    std::vector<std::uint32_t> filed_;
    bool refiled_ = false;
    /// Parallel to filed_: see filedCircle().
    std::vector<FiledCircle> filedCircles_;

    /// queryOverlapping()'s sub-cells: a bucket is split this many ways on
    /// each axis, 75 units at the default cell, a little wider than a fast
    /// shot's whole query. Finer files a petal ring's petals under more
    /// sub-cells each and a boss under up to the square of this.
    static constexpr int kFineSplit = 8;
    static constexpr int kFineCells = kFineSplit * kFineSplit;
    /// One bucket split: sub-cell `c`'s entries are entries[start[c],
    /// start[c + 1]), sub-cells row by row, so a span of one row is one run.
    /// An entity is under every sub-cell of the bucket its circle touches.
    struct FineBucket {
        std::array<std::uint32_t, kFineCells + 1> start{};
        std::vector<Entity> entries;
        std::size_t memberCount = 0;
    };
    /// Splits made this epoch, reused from one epoch to the next for their
    /// capacity: fine_[0, fineUsed_) are live.
    mutable std::vector<FineBucket> fine_;
    mutable std::size_t fineUsed_ = 0;
    // Split a crowded cell into smaller buckets.
    // Time O(entries + subcellRefs), space O(subcellRefs) (constant for a cached split).
    const FineBucket& fineBucket(const Layer& source, const Bucket& bucket, int cx, int cy) const;
    // Find the subcell index.
    // Time O(1), space O(1).
    int fineIndex(double offset) const;
};

} // namespace flix
