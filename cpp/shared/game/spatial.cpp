// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "shared/game/spatial.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "shared/game/realm.h"
#include "shared/game/terrain.h"

namespace flix {

// Resize the layer.
// Time O(rows + oldRows), space O(rows) (row indices only).
void SpatialGrid::Layer::resize(double span, double invCellSize) {
    const double side = std::isfinite(span) && span > 0 ? span : kWorldSize;
    const int axis =
        clamp(static_cast<int>(std::ceil(std::min(side, 1e9) * invCellSize)), 1, kMaxAxisCells);
    if (axis == rows && !slots.empty()) return;
    cols = rows = axis;
    slots.clear();
    slots.resize(rows);
}

// Set up the spatial index.
// Time O(realms + rows), space O(rows).
SpatialGrid::SpatialGrid(double cellSize, Storage storage) : storage_(storage) {
    if (std::isfinite(cellSize) && cellSize > 1.0) cellSize_ = cellSize;
    invCellSize_ = 1.0 / cellSize_;

    // Before maps load, only the built-in realms have known dimensions.
    for (int i = 0; i < kMaxRealms; ++i) {
        const Realm realm = static_cast<Realm>(i);
        double span = 1.0;
        if (realm == Realm::Overworld)
            span = kWorldSize;
        else if (realm == Realm::Arena)
            span = kArenaWorldSize;
        else if (realm == kWavesRealm)
            span = kWavesWorldSize;
        else if (realm == Realm::Maze)
            span = activeMaze().worldSize();
        Layer& target = layer(realm);
        target.base = static_cast<std::uint32_t>(i * kMaxAxisCells * kMaxAxisCells);
        target.resize(span, invCellSize_);
    }
}

// Size the grid to fit the realms.
// Time O(realms + rows), space O(rows).
void SpatialGrid::sizeToRealms(const Terrain& terrain) {
    for (int i = 0; i < kMaxRealms; ++i) {
        const Realm realm = static_cast<Realm>(i);
        Layer& target = layer(realm);
        const bool live = !isWorldRealm(realm) || terrain.hasMap(realm);
        target.resize(live ? terrain.realmSize(realm) : 1.0, invCellSize_);
        target.wrap = terrain.isEndless(realm);
    }
    clear();
}

// Find a cell without allocating storage.
// Time O(1), space O(1).
const SpatialGrid::Bucket* SpatialGrid::findBucket(const Layer& source, int cx, int cy) const {
    const int y = source.coordinate(cy, source.rows);
    const auto& row = source.slots[y];
    if (row.empty()) return nullptr;
    const int x = source.coordinate(cx, source.cols);
    const auto slot = row[x];
    if (slot >= used_ || buckets_[slot].key != source.key(x, y)) return nullptr;
    return &buckets_[slot];
}

// Get or create a cell bucket.
// Time O(1), space O(1) (amortized after row allocation).
SpatialGrid::Bucket& SpatialGrid::getBucket(Layer& target, int cx, int cy) {
    const int y = target.coordinate(cy, target.rows);
    const int x = target.coordinate(cx, target.cols);
    auto& row = target.slots[y];
    if (row.empty()) row.resize(target.cols, UINT32_MAX);
    auto& slot = row[x];
    const auto key = target.key(x, y);
    if (slot < used_ && buckets_[slot].key == key) return buckets_[slot];

    if (used_ == buckets_.size()) buckets_.emplace_back();
    slot = static_cast<std::uint32_t>(used_++);
    Bucket& bucket = buckets_[slot];
    bucket.key = key;
    bucket.members.clear();
    bucket.fineSlot = 0;
    return bucket;
}

// Convert cell coordinates to a bucket index.
// Time O(1), space O(1).
int SpatialGrid::cellIndex(double offset, double invCellSize, int axisCells) {
    const double c = std::floor(offset * invCellSize);
    // Written as failed comparisons so NaN lands in cell 0 instead of taking
    // an undefined trip through the cast.
    if (!(c > 0.0)) return 0;
    if (!(c < static_cast<double>(axisCells))) return axisCells - 1;
    return static_cast<int>(c);
}

// Wrap the cell coordinate into range.
// Time O(1), space O(1).
int SpatialGrid::wrappedCell(double cell) {
    // An endless realm has no far edge, so past what an int counts the cells
    // are counted round again: by a multiple of every layer's axis, so a cell
    // keeps its slot.
    constexpr double kLap = 1 << 30;
    if (!std::isfinite(cell)) return 0;
    if (cell > -kLap && cell < kLap) return static_cast<int>(cell);
    return static_cast<int>(cell - kLap * std::floor(cell / kLap));
}

// Find the cells an extent covers on one axis.
// Time O(1), space O(1).
SpatialGrid::Walk SpatialGrid::walk(const Layer& layer, double lo, double hi, int axis) const {
    Walk out;
    if (!layer.wrap) {
        out.from = cellIndex(lo, invCellSize_, axis);
        out.to = cellIndex(hi, invCellSize_, axis);
        out.corner = out.from * cellSize_;
        return out;
    }
    const double first = std::floor(lo * invCellSize_), last = std::floor(hi * invCellSize_);
    out.from = wrappedCell(first);
    // Never more than once round the layer.
    out.to = out.from + static_cast<int>(std::min(last - first, static_cast<double>(axis - 1)));
    out.corner = first * cellSize_;
    return out;
}

// Start a new grid pass.
// Time O(1), space O(1) (amortized over epoch rollover).
void SpatialGrid::clear() {
    used_ = 0;
    fineUsed_ = 0;
    inserted_ = 0;
    refiled_ = false;
    if (++epoch_ == 0) {
        std::fill(filed_.begin(), filed_.end(), 0);
        epoch_ = 1;
    }
}

// Index a body in the cells it overlaps.
// Time O(cells + newSlots), space O(cells + newSlots) (amortized over buffer growth).
void SpatialGrid::insert(Entity e, Realm realm, Vec2 position, double radius) {
    if (e == NULL_ENTITY) return;
    // A NaN position cannot be found by any query, so filing it would only
    // give a later reader a corrupt candidate to trip over.
    if (!std::isfinite(position.x) || !std::isfinite(position.y)) return;
    const double filedRadius = radius;
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;

    const std::uint32_t idx = entityIndex(e);
    if (idx >= stamp_.size()) {
        // Grown here rather than in query(), so the read path never allocates.
        stamp_.resize(std::max<std::size_t>(static_cast<std::size_t>(idx) + 1, stamp_.size() * 2), 0);
        filed_.resize(stamp_.size(), 0);
        if (storage_ == Storage::Circles) filedCircles_.resize(stamp_.size());
    }
    if (filed_[idx] == epoch_) refiled_ = true;
    filed_[idx] = epoch_;
    if (storage_ == Storage::Circles) filedCircles_[idx] = FiledCircle{position, filedRadius};

    Layer& target = layer(realm);
    const auto [x0, x1, left] = walk(target, position.x - radius, position.x + radius, target.cols);
    const auto [y0, y1, top] = walk(target, position.y - radius, position.y + radius, target.rows);
    for (int cy = y0; cy <= y1; ++cy) {
        for (int cx = x0; cx <= x1; ++cx) {
            getBucket(target, cx, cy).members.push_back(e);
        }
    }
    ++inserted_;
}

// Find nearby bodies.
// Time O(cells + entries), space O(hits) (amortized, counting the output).
void SpatialGrid::query(Realm realm, Vec2 center, double radius, std::vector<Entity>& out) const {
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;
    queryRect(realm, Vec2{center.x - radius, center.y - radius},
              Vec2{center.x + radius, center.y + radius}, out);
}

// Find bodies in a rectangular area.
// Time O(cells + entries), space O(hits) (amortized, counting the output).
void SpatialGrid::queryRect(Realm realm, const Rect& area, std::vector<Entity>& out) const {
    queryRect(realm, Vec2{area.left(), area.top()}, Vec2{area.right(), area.bottom()}, out);
}

// Find bodies in a rectangular area.
// Time O(cells + entries), space O(hits) (amortized, counting the output).
void SpatialGrid::queryRect(Realm realm, Vec2 min, Vec2 max, std::vector<Entity>& out) const {
    out.clear();
    if (!std::isfinite(min.x) || !std::isfinite(min.y) || !std::isfinite(max.x) ||
        !std::isfinite(max.y)) {
        return;
    }
    if (min.x > max.x) std::swap(min.x, max.x);
    if (min.y > max.y) std::swap(min.y, max.y);

    const Layer& source = layer(realm);
    const auto [x0, x1, left] = walk(source, min.x, max.x, source.cols);
    const auto [y0, y1, top] = walk(source, min.y, max.y, source.rows);

    // A single bucket is already unique unless someone filed an entity twice.
    if (x0 == x1 && y0 == y1 && !refiled_) {
        if (const Bucket* bucket = findBucket(source, x0, y0)) {
            out.assign(bucket->members.begin(), bucket->members.end());
        }
        return;
    }

    if (++queryEpoch_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), 0);
        queryEpoch_ = 1;
    }
    for (int cy = y0; cy <= y1; ++cy) {
        for (int cx = x0; cx <= x1; ++cx) {
            const Bucket* bucket = findBucket(source, cx, cy);
            if (!bucket) continue;
            // Room for the whole bucket, then written through a pointer and
            // trimmed to what was kept: a push_back per candidate was half of
            // what a query cost.
            const std::size_t base = out.size();
            out.resize(base + bucket->members.size());
            Entity* write = out.data() + base;
            for (const Entity e : bucket->members) {
                const std::uint32_t idx = entityIndex(e);
                if (idx < stamp_.size()) {
                    if (stamp_[idx] == queryEpoch_) continue; // another of its cells
                    stamp_[idx] = queryEpoch_;
                }
                *write++ = e;
            }
            out.resize(static_cast<std::size_t>(write - out.data()));
        }
    }
}

// Find the subcell index.
// Time O(1), space O(1).
int SpatialGrid::fineIndex(double offset) const {
    return cellIndex(offset, invCellSize_ * kFineSplit, kFineSplit);
}

// Split a crowded cell into smaller buckets.
// Time O(entries + subcellRefs), space O(subcellRefs) (constant for a cached split).
const SpatialGrid::FineBucket& SpatialGrid::fineBucket(const Layer& source, const Bucket& bucket,
                                                       int cx, int cy) const {
    // A later insert changes the count. Rebuild in place so alternating
    // inserts and queries never need more than one split for this cell.
    if (bucket.fineSlot == 0) {
        if (fineUsed_ == fine_.size()) fine_.emplace_back();
        bucket.fineSlot = static_cast<std::uint32_t>(++fineUsed_);
    } else if (fine_[bucket.fineSlot - 1].memberCount == bucket.members.size()) {
        return fine_[bucket.fineSlot - 1];
    }
    FineBucket& split = fine_[bucket.fineSlot - 1];
    split.memberCount = bucket.members.size();

    const Vec2 corner{cx * cellSize_, cy * cellSize_};
    const auto& members = bucket.members;
    // Build the span.
    // Callback time O(1), space O(1).
    const auto span = [&](const FiledCircle& circle, int& x0, int& x1, int& y0, int& y1) {
        // insert()'s own clamp, so a sub-cell covers what its bucket does.
        const double r = std::isfinite(circle.radius) && circle.radius > 0.0 ? circle.radius : 0.0;
        const double dx = source.sameLap(circle.position.x - corner.x, source.cols * cellSize_);
        const double dy = source.sameLap(circle.position.y - corner.y, source.rows * cellSize_);
        x0 = fineIndex(dx - r);
        x1 = fineIndex(dx + r);
        y0 = fineIndex(dy - r);
        y1 = fineIndex(dy + r);
    };

    // A counting sort: counted one sub-cell along, so that once summed each
    // entry is where its own sub-cell starts.
    split.start.fill(0);
    for (const Entity e : members) {
        int x0, x1, y0, y1;
        span(filedCircles_[entityIndex(e)], x0, x1, y0, y1);
        for (int sy = y0; sy <= y1; ++sy) {
            for (int sx = x0; sx <= x1; ++sx)
                ++split.start[sy * kFineSplit + sx + 1];
        }
    }
    for (int c = 1; c <= kFineCells; ++c)
        split.start[c] += split.start[c - 1];
    split.entries.resize(split.start[kFineCells]);
    std::array<std::uint32_t, kFineCells> cursor;
    std::copy(split.start.begin(), split.start.begin() + kFineCells, cursor.begin());
    for (const Entity e : members) {
        const FiledCircle& circle = filedCircles_[entityIndex(e)];
        int x0, x1, y0, y1;
        span(circle, x0, x1, y0, y1);
        for (int sy = y0; sy <= y1; ++sy) {
            for (int sx = x0; sx <= x1; ++sx) {
                split.entries[cursor[sy * kFineSplit + sx]++] = e;
            }
        }
    }
    return split;
}

// Find bodies overlapping the query circle.
// Time O(cells + entries + splitWork), space O(hits + newRefs) (including lazy splits).
void SpatialGrid::queryOverlapping(Realm realm, Vec2 center, double radius,
                                   std::vector<Entity>& out) const {
    if (storage_ == Storage::CandidatesOnly || refiled_) {
        query(realm, center, radius, out);
        return;
    }
    out.clear();
    if (!std::isfinite(center.x) || !std::isfinite(center.y)) return;
    if (!std::isfinite(radius) || radius < 0.0) radius = 0.0;

    const Layer& source = layer(realm);
    const Vec2 min{center.x - radius, center.y - radius};
    const Vec2 max{center.x + radius, center.y + radius};
    const auto [x0, x1, left] = walk(source, min.x, max.x, source.cols);
    const auto [y0, y1, top] = walk(source, min.y, max.y, source.rows);

    // Every answer is stamped, because a body touching two sub-cells or two
    // buckets is under both -- but only once it has passed the overlap test,
    // which is what turns most entries away.
    if (++queryEpoch_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), 0);
        queryEpoch_ = 1;
    }
    for (int cy = y0; cy <= y1; ++cy) {
        for (int cx = x0; cx <= x1; ++cx) {
            const Bucket* bucket = findBucket(source, cx, cy);
            if (!bucket) continue;
            const FineBucket& split = fineBucket(source, *bucket, cx, cy);
            // Where the cell is under the query, whichever lap its number is on.
            const Vec2 corner{left + (cx - x0) * cellSize_, top + (cy - y0) * cellSize_};
            const int sx0 = fineIndex(min.x - corner.x);
            const int sx1 = fineIndex(max.x - corner.x);
            const int sy0 = fineIndex(min.y - corner.y);
            const int sy1 = fineIndex(max.y - corner.y);
            for (int sy = sy0; sy <= sy1; ++sy) {
                const std::uint32_t begin = split.start[sy * kFineSplit + sx0];
                const std::uint32_t end = split.start[sy * kFineSplit + sx1 + 1];
                for (std::uint32_t i = begin; i < end; ++i) {
                    const Entity entity = split.entries[i];
                    const auto idx = entityIndex(entity);
                    const FiledCircle& circle = filedCircles_[idx];
                    const double reach =
                        radius + (std::isnan(circle.radius) ? std::numeric_limits<double>::infinity()
                                                            : std::max(0.0, circle.radius));
                    if (distanceSq(circle.position, center) > reach * reach) continue;
                    if (stamp_[idx] == queryEpoch_) continue; // another of its cells
                    stamp_[idx] = queryEpoch_;
                    out.push_back(entity);
                }
            }
        }
    }
}

// Count the entries reserved in pooled buckets.
// Time O(pooledBuckets), space O(1).
std::size_t SpatialGrid::reservedEntries() const {
    std::size_t total = 0;
    for (const auto& bucket : buckets_)
        total += bucket.members.capacity();
    return total;
}

} // namespace flix
