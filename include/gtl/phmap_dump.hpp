#ifndef phmap_dump_hpp_guard_
#define phmap_dump_hpp_guard_

// ---------------------------------------------------------------------------
// Copyright (c) 2019-2022, Gregory Popovitch - greg7mdp@gmail.com
//
//       providing dump/load/mmap_load
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
// ---------------------------------------------------------------------------

#include "phmap.hpp"
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

namespace gtl {

namespace type_traits_internal {

#if defined(__GLIBCXX__) && __GLIBCXX__ < 20150801
template<typename T>
struct IsTriviallyCopyable : public std::integral_constant<bool, __has_trivial_copy(T)> {};
#else
template<typename T>
struct IsTriviallyCopyable : public std::is_trivially_copyable<T> {};
#endif

template<class T1, class T2>
struct IsTriviallyCopyable<std::pair<T1, T2>> {
    static constexpr bool value = IsTriviallyCopyable<T1>::value && IsTriviallyCopyable<T2>::value;
};
}

class BinaryInputArchive;
class BinaryOutputArchive;

// ------------------------------------------------------------------------
// phmap_dump/phmap_load learn about an I/O failure of gtl's own archives
// through this hook. Any other archive type (cereal's, or a user's own)
// matches the default below and is assumed to succeed, exactly as before, so
// its return value is never taken into account. A custom archive can opt in
// by providing its own overload, which is found through ADL.
// ------------------------------------------------------------------------
template<class Archive>
inline bool phmap_archive_ok(const Archive&) {
    return true;
}

inline bool phmap_archive_ok(const BinaryOutputArchive& ar);
inline bool phmap_archive_ok(const BinaryInputArchive& ar);

namespace priv {

#if !defined(GTL_NON_DETERMINISTIC) && !defined(GTL_DISABLE_DUMP)

static constexpr size_t s_version_base = std::numeric_limits<size_t>::max() - 32;
static constexpr size_t s_version      = s_version_base + 1;

// ------------------------------------------------------------------------
// dump/load for raw_hash_set
// ------------------------------------------------------------------------
template<class Policy, class Hash, class Eq, class Alloc>
template<typename OutputArchive>
bool raw_hash_set<Policy, Hash, Eq, Alloc>::phmap_dump(OutputArchive& ar) const {
    static_assert(type_traits_internal::IsTriviallyCopyable<value_type>::value,
                  "value_type should be trivially copyable");
    static_assert(std::is_same<typename Policy::is_flat, std::true_type>::value,
                  "dump/load is only supported for flat containers");

    ar.saveBinary(&s_version, sizeof(size_t));
    ar.saveBinary(&size_, sizeof(size_t));
    ar.saveBinary(&capacity_, sizeof(size_t));
    if (!phmap_archive_ok(ar))
        return false;
    if (size_ == 0)
        return true;
    ar.saveBinary(&growth_left(), sizeof(size_t));
    ar.saveBinary(ctrl_, sizeof(ctrl_t) * (capacity_ + Group::kWidth + 1));
    ar.saveBinary(slots_, sizeof(slot_type) * capacity_);
    return phmap_archive_ok(ar);
}

template<class Policy, class Hash, class Eq, class Alloc>
template<typename InputArchive>
bool raw_hash_set<Policy, Hash, Eq, Alloc>::phmap_load(InputArchive& ar) {
    static_assert(type_traits_internal::IsTriviallyCopyable<value_type>::value,
                  "value_type should be trivially copyable");
    static_assert(std::is_same<typename Policy::is_flat, std::true_type>::value,
                  "dump/load is only supported for flat containers");
    raw_hash_set<Policy, Hash, Eq, Alloc>().swap(*this); // clear any existing content

    // a short read or a corrupt growth_left leaves ctrl_/slots_ holding bytes we
    // cannot use, so mark every slot empty and release the storage instead of
    // keeping a table built on them. Only reached once initialize_slots() has run.
    auto reject = [this]() {
        reset_ctrl(capacity_);
        destroy_slots();
        return false;
    };

    // Read the header into locals, and only store them in size_/capacity_ once the
    // storage they describe exists. So neither a short read nor a throwing
    // initialize_slots() (capacity too large, or std::bad_alloc) can leave
    // size_/capacity_ describing storage this table does not have.
    size_t version = 0, sz = 0, cap = 0;
    ar.loadBinary(&version, sizeof(size_t));
    if (version <= s_version_base) {
        // we didn't store the version, version actually contains the size
        // we didn't store growth_left either
        sz      = version;
        version = 0;
    } else {
        ar.loadBinary(&sz, sizeof(size_t));
        version -= s_version_base;
    }
    ar.loadBinary(&cap, sizeof(size_t));
    if (!phmap_archive_ok(ar))
        return false;

    // reject a header that no table could have produced (e.g. a size without
    // storage), as the ctrl_/slots_ reads below are sized from these fields.
    if ((cap && !IsValidCapacity(cap)) || sz > (cap ? CapacityToGrowth(cap) : 0))
        return false;

    if (cap) {
        // allocate memory for ctrl_ and slots_. growth_left() is set from the
        // archive, or recomputed by drop_deletes_without_resize(), below.
        initialize_slots(cap);
    }
    size_     = sz;
    capacity_ = cap;
    if (size_ == 0)
        return true;
    size_t archived_growth_left = 0;
    if (version > 0)
        ar.loadBinary(&archived_growth_left, sizeof(size_t));
    ar.loadBinary(ctrl_, sizeof(ctrl_t) * (capacity_ + Group::kWidth + 1));
    ar.loadBinary(slots_, sizeof(slot_type) * capacity_);
    if (!phmap_archive_ok(ar))
        return reject();

    // Rebuild the sentinel and cloned bytes instead of trusting the archived
    // copies: archives written before reset_ctrl() initialised the whole ctrl
    // array can carry uninitialised cloned bytes. This touches at most
    // Group::kWidth + 1 bytes and matches what set_ctrl() maintains.
    ctrl_[capacity_] = kSentinel;
    std::memset(ctrl_ + capacity_ + 1, kEmpty, Group::kWidth);
    std::memcpy(ctrl_ + capacity_ + 1, ctrl_, (std::min)(capacity_, size_t(Group::kWidth)));

    if (version > 0) {
        // growth_left should be restored after calling initialize_slots() which resets it.
        // The archive is assumed to come from phmap_dump(): the ctrl bytes and
        // slots are trusted as-is. This O(1) bound only rejects an obviously
        // corrupt growth_left (e.g. SIZE_MAX); it does not account for deleted
        // slots, which inserts reuse without consuming growth_left.
        // size_ <= CapacityToGrowth(capacity_) was checked above, so the
        // subtraction cannot underflow.
        if (archived_growth_left > CapacityToGrowth(capacity_) - size_)
            return reject();
        growth_left() = archived_growth_left;
    } else {
        drop_deletes_without_resize(); // because we didn't load `&growth_left()`
    }
    return true;
}

// ------------------------------------------------------------------------
// dump/load for parallel_hash_set
// ------------------------------------------------------------------------
template<size_t N,
         template<class, class, class, class>
         class RefSet,
         class Mtx_,
         class AuxCont,
         class Policy,
         class Hash,
         class Eq,
         class Alloc>
template<typename OutputArchive>
bool parallel_hash_set<N, RefSet, Mtx_, AuxCont, Policy, Hash, Eq, Alloc>::phmap_dump(OutputArchive& ar) const {
    static_assert(type_traits_internal::IsTriviallyCopyable<value_type>::value,
                  "value_type should be trivially copyable");
    static_assert(std::is_same<typename Policy::is_flat, std::true_type>::value,
                  "dump/load is only supported for flat containers");

    size_t submap_count = subcnt();
    ar.saveBinary(&submap_count, sizeof(size_t));
    if (!phmap_archive_ok(ar))
        return false;
    for (size_t i = 0; i < sets_.size(); ++i) {
        auto&                         inner = sets_[i];
        typename Lockable::UniqueLock m(const_cast<Inner&>(inner));
        if (!inner.set_.phmap_dump(ar)) {
            std::cerr << "Failed to dump submap " << i << std::endl;
            return false;
        }
    }
    return true;
}

template<size_t N,
         template<class, class, class, class>
         class RefSet,
         class Mtx_,
         class AuxCont,
         class Policy,
         class Hash,
         class Eq,
         class Alloc>
template<typename InputArchive>
bool parallel_hash_set<N, RefSet, Mtx_, AuxCont, Policy, Hash, Eq, Alloc>::phmap_load(InputArchive& ar) {
    static_assert(type_traits_internal::IsTriviallyCopyable<value_type>::value,
                  "value_type should be trivially copyable");
    static_assert(std::is_same<typename Policy::is_flat, std::true_type>::value,
                  "dump/load is only supported for flat containers");

    size_t submap_count = 0;
    ar.loadBinary(&submap_count, sizeof(size_t));
    if (!phmap_archive_ok(ar))
        return false;
    if (submap_count != subcnt()) {
        std::cerr << "submap count(" << submap_count << ") != N(" << N << ")" << std::endl;
        return false;
    }

    for (size_t i = 0; i < submap_count; ++i) {
        auto&                         inner = sets_[i];
        typename Lockable::UniqueLock m(const_cast<Inner&>(inner));
        if (!inner.set_.phmap_load(ar)) {
            std::cerr << "Failed to load submap " << i << std::endl;
            return false;
        }
    }
    return true;
}

#endif // !defined(GTL_NON_DETERMINISTIC) && !defined(GTL_DISABLE_DUMP)

} // namespace priv

// ------------------------------------------------------------------------
// BinaryArchive
//       Write to / read from either a file (closed when the archive object is
//       destroyed) or a caller-provided stream.
// ------------------------------------------------------------------------

// ------------------------------------------------------------------------
// ------------------------------------------------------------------------
class BinaryOutputArchive {
public:
    BinaryOutputArchive(const char* file_path)
        : ofs_(std::make_unique<std::ofstream>(file_path,
                                               std::ofstream::out | std::ofstream::trunc | std::ofstream::binary))
        , os_(ofs_.get()) {}

    BinaryOutputArchive(std::ostream& os)
        : os_(&os) {}

    ~BinaryOutputArchive() = default;
    BinaryOutputArchive(const BinaryOutputArchive&) = delete;
    BinaryOutputArchive& operator=(const BinaryOutputArchive&) = delete;

    bool saveBinary(const void* p, size_t sz) {
        os_->write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(sz));
        return ok();
    }

    template<typename V>
    typename std::enable_if<type_traits_internal::IsTriviallyCopyable<V>::value, bool>::type saveBinary(const V& v) {
        os_->write(reinterpret_cast<const char*>(&v), sizeof(V));
        return ok();
    }

    template<typename Map>
    auto saveBinary(const Map& v) -> decltype(v.phmap_dump(*this), bool()) {
        return v.phmap_dump(*this);
    }

    bool ok() const { return !os_->fail(); }

private:
    std::unique_ptr<std::ofstream> ofs_; // set only when we opened the file ourselves
    std::ostream*                  os_;
};

class BinaryInputArchive {
public:
    BinaryInputArchive(const char* file_path)
        : ifs_(std::make_unique<std::ifstream>(file_path, std::ifstream::in | std::ifstream::binary))
        , is_(ifs_.get()) {}

    BinaryInputArchive(std::istream& is)
        : is_(&is) {}

    ~BinaryInputArchive() = default;
    BinaryInputArchive(const BinaryInputArchive&) = delete;
    BinaryInputArchive& operator=(const BinaryInputArchive&) = delete;

    bool loadBinary(void* p, size_t sz) {
        is_->read(reinterpret_cast<char*>(p), static_cast<std::streamsize>(sz));
        return ok();
    }

    template<typename V>
    typename std::enable_if<type_traits_internal::IsTriviallyCopyable<V>::value, bool>::type loadBinary(V* v) {
        is_->read(reinterpret_cast<char*>(v), sizeof(V));
        return ok();
    }

    template<typename Map>
    auto loadBinary(Map* v) -> decltype(v->phmap_load(*this), bool()) {
        return v->phmap_load(*this);
    }

    bool ok() const { return !is_->fail(); }

private:
    std::unique_ptr<std::ifstream> ifs_; // set only when we opened the file ourselves
    std::istream*                  is_;
};

inline bool phmap_archive_ok(const BinaryOutputArchive& ar) {
    return ar.ok();
}
inline bool phmap_archive_ok(const BinaryInputArchive& ar) {
    return ar.ok();
}

} // namespace gtl

#ifdef CEREAL_SIZE_TYPE

template<class T>
using PhmapTrivCopyable = typename gtl::type_traits_internal::IsTriviallyCopyable<T>;

namespace cereal {
// Overload Cereal serialization code for gtl::flat_hash_map
// -----------------------------------------------------------
template<class K, class V, class Hash, class Eq, class A>
void save(typename std::enable_if<PhmapTrivCopyable<K>::value && PhmapTrivCopyable<V>::value,
                                  typename cereal::BinaryOutputArchive>::type& ar,
          gtl::flat_hash_map<K, V, Hash, Eq, A> const&                         hmap) {
    hmap.phmap_dump(ar);
}

template<class K, class V, class Hash, class Eq, class A>
void load(typename std::enable_if<PhmapTrivCopyable<K>::value && PhmapTrivCopyable<V>::value,
                                  typename cereal::BinaryInputArchive>::type& ar,
          gtl::flat_hash_map<K, V, Hash, Eq, A>&                              hmap) {
    hmap.phmap_load(ar);
}

// Overload Cereal serialization code for gtl::parallel_flat_hash_map
// --------------------------------------------------------------------
template<class K, class V, class Hash, class Eq, class A, size_t N, class Mtx_>
void save(typename std::enable_if<PhmapTrivCopyable<K>::value && PhmapTrivCopyable<V>::value,
                                  typename cereal::BinaryOutputArchive>::type& ar,
          gtl::parallel_flat_hash_map<K, V, Hash, Eq, A, N, Mtx_> const&       hmap) {
    hmap.phmap_dump(ar);
}

template<class K, class V, class Hash, class Eq, class A, size_t N, class Mtx_>
void load(typename std::enable_if<PhmapTrivCopyable<K>::value && PhmapTrivCopyable<V>::value,
                                  typename cereal::BinaryInputArchive>::type& ar,
          gtl::parallel_flat_hash_map<K, V, Hash, Eq, A, N, Mtx_>&            hmap) {
    hmap.phmap_load(ar);
}

// Overload Cereal serialization code for gtl::flat_hash_set
// -----------------------------------------------------------
template<class K, class Hash, class Eq, class A>
void save(typename std::enable_if<PhmapTrivCopyable<K>::value, typename cereal::BinaryOutputArchive>::type& ar,
          gtl::flat_hash_set<K, Hash, Eq, A> const&                                                         hset) {
    hset.phmap_dump(ar);
}

template<class K, class Hash, class Eq, class A>
void load(typename std::enable_if<PhmapTrivCopyable<K>::value, typename cereal::BinaryInputArchive>::type& ar,
          gtl::flat_hash_set<K, Hash, Eq, A>&                                                              hset) {
    hset.phmap_load(ar);
}

// Overload Cereal serialization code for gtl::parallel_flat_hash_set
// --------------------------------------------------------------------
template<class K, class Hash, class Eq, class A, size_t N, class Mtx_>
void save(typename std::enable_if<PhmapTrivCopyable<K>::value, typename cereal::BinaryOutputArchive>::type& ar,
          gtl::parallel_flat_hash_set<K, Hash, Eq, A, N, Mtx_> const&                                       hset) {
    hset.phmap_dump(ar);
}

template<class K, class Hash, class Eq, class A, size_t N, class Mtx_>
void load(typename std::enable_if<PhmapTrivCopyable<K>::value, typename cereal::BinaryInputArchive>::type& ar,
          gtl::parallel_flat_hash_set<K, Hash, Eq, A, N, Mtx_>&                                            hset) {
    hset.phmap_load(ar);
}
}

#endif

#endif // phmap_dump_hpp_guard_
