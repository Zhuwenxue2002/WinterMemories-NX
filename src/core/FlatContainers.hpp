#pragma once

#include <algorithm>
#include <cassert>
#include <compare>
#include <concepts>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace winter {

// Tag type for zero-copy bulk construction from pre-sorted, unique containers/ranges.
struct sorted_unique_t {
    explicit sorted_unique_t() = default;
};

inline constexpr sorted_unique_t sorted_unique{};

namespace detail {

template <class Compare>
concept TransparentCompare = requires { typename Compare::is_transparent; };

template <class K, class Iter, class ConstIter>
concept TransparentEraseKey =
    !std::is_convertible_v<K, Iter> && !std::is_convertible_v<K, ConstIter>;

template <class Compare, class Key, class K>
concept TransparentComparable =
    TransparentCompare<Compare> && !std::same_as<std::remove_cvref_t<K>, Key> &&
    requires(const Compare& c, const Key& k, const std::remove_cvref_t<K>& x) {
        { c(k, x) } -> std::convertible_to<bool>;
        { c(x, k) } -> std::convertible_to<bool>;
    };

} // namespace detail

// Sorted contiguous parallel-vector associative map.
// Replaces libstdc++ flat_map to avoid the devkitA64 GCC 15.2/16.1 bug where
// non-const lvalue keys passed to forwarding-reference modifiers were
// unconditionally moved from.
template <class Key, class T, class Compare = std::less<Key>>
class FlatMap {
    static_assert(!std::is_same_v<Key, bool>,
                  "winter::FlatMap does not support bool keys (std::vector<bool> lacks Key&)");
    static_assert(!std::is_same_v<T, bool>,
                  "winter::FlatMap does not support bool mapped values; use std::uint8_t");

  public:
    using key_type = Key;
    using mapped_type = T;
    using value_type = std::pair<Key, T>;
    using key_compare = Compare;
    using key_container_type = std::vector<Key>;
    using mapped_container_type = std::vector<T>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = std::pair<const Key&, T&>;
    using const_reference = std::pair<const Key&, const T&>;

    class value_compare {
        friend class FlatMap;

      protected:
        [[no_unique_address]] Compare comp_{};
        explicit value_compare(Compare c) : comp_(std::move(c)) {}

      public:
        bool operator()(const value_type& lhs, const value_type& rhs) const {
            return comp_(lhs.first, rhs.first);
        }
        bool operator()(const const_reference& lhs, const const_reference& rhs) const {
            return comp_(lhs.first, rhs.first);
        }
    };

  private:
    template <bool IsConst>
    class Iterator {
        friend class FlatMap;
        friend class Iterator<!IsConst>;

        using KeyPtr = const Key*;
        using ValPtr = std::conditional_t<IsConst, const T*, T*>;

        KeyPtr key_ = nullptr;
        ValPtr val_ = nullptr;

        constexpr Iterator(KeyPtr k, ValPtr v) noexcept : key_(k), val_(v) {}

      public:
        using iterator_concept = std::random_access_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type = std::pair<Key, T>;
        using difference_type = std::ptrdiff_t;
        using reference =
            std::conditional_t<IsConst, std::pair<const Key&, const T&>, std::pair<const Key&, T&>>;

        struct ArrowProxy {
            reference ref;
            constexpr reference* operator->() noexcept { return &ref; }
            constexpr const reference* operator->() const noexcept { return &ref; }
        };
        using pointer = ArrowProxy;

        constexpr Iterator() noexcept = default;
        constexpr Iterator(const Iterator&) noexcept = default;
        constexpr Iterator(Iterator&&) noexcept = default;
        constexpr Iterator& operator=(const Iterator&) noexcept = default;
        constexpr Iterator& operator=(Iterator&&) noexcept = default;

        template <bool OtherConst>
            requires(IsConst && !OtherConst)
        constexpr Iterator(const Iterator<OtherConst>& other) noexcept
            : key_(other.key_), val_(other.val_) {}

        [[nodiscard]] constexpr reference operator*() const noexcept {
            return reference{*key_, *val_};
        }

        [[nodiscard]] constexpr ArrowProxy operator->() const noexcept {
            return ArrowProxy{reference{*key_, *val_}};
        }

        [[nodiscard]] constexpr reference operator[](difference_type n) const noexcept {
            return reference{*(key_ + n), *(val_ + n)};
        }

        constexpr Iterator& operator++() noexcept {
            ++key_;
            ++val_;
            return *this;
        }

        constexpr Iterator operator++(int) noexcept {
            Iterator tmp = *this;
            ++(*this);
            return tmp;
        }

        constexpr Iterator& operator--() noexcept {
            --key_;
            --val_;
            return *this;
        }

        constexpr Iterator operator--(int) noexcept {
            Iterator tmp = *this;
            --(*this);
            return tmp;
        }

        constexpr Iterator& operator+=(difference_type n) noexcept {
            if (n != 0) {
                key_ += n;
                val_ += n;
            }
            return *this;
        }

        constexpr Iterator& operator-=(difference_type n) noexcept {
            if (n != 0) {
                key_ -= n;
                val_ -= n;
            }
            return *this;
        }

        [[nodiscard]] friend constexpr Iterator operator+(Iterator it, difference_type n) noexcept {
            it += n;
            return it;
        }

        [[nodiscard]] friend constexpr Iterator operator+(difference_type n, Iterator it) noexcept {
            it += n;
            return it;
        }

        [[nodiscard]] friend constexpr Iterator operator-(Iterator it, difference_type n) noexcept {
            it -= n;
            return it;
        }

        [[nodiscard]] friend constexpr difference_type operator-(const Iterator& a,
                                                                 const Iterator& b) noexcept {
            return a.key_ - b.key_;
        }

        [[nodiscard]] friend constexpr bool operator==(const Iterator& a,
                                                       const Iterator& b) noexcept {
            return a.key_ == b.key_;
        }

        [[nodiscard]] friend constexpr auto operator<=>(const Iterator& a,
                                                        const Iterator& b) noexcept {
            return a.key_ <=> b.key_;
        }
    };

  public:
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    FlatMap() = default;

    explicit FlatMap(const Compare& comp) : comp_(comp) {}

    FlatMap(const FlatMap&) = default;

    FlatMap(FlatMap&& other) noexcept(std::is_nothrow_move_constructible_v<Compare>)
        : keys_(std::move(other.keys_)),
          values_(std::move(other.values_)),
          comp_(std::move(other.comp_)) {
        other.keys_.clear();
        other.values_.clear();
    }

    FlatMap& operator=(const FlatMap& other) {
        if (this != &other) {
            FlatMap tmp(other);
            *this = std::move(tmp);
        }
        return *this;
    }

    FlatMap& operator=(FlatMap&& other) noexcept(std::is_nothrow_move_assignable_v<Compare>) {
        if (this != &other) {
            keys_ = std::move(other.keys_);
            values_ = std::move(other.values_);
            comp_ = std::move(other.comp_);
            other.keys_.clear();
            other.values_.clear();
        }
        return *this;
    }

    FlatMap(sorted_unique_t, std::vector<Key> keys, std::vector<T> values,
            const Compare& comp = Compare())
        : keys_(std::move(keys)), values_(std::move(values)), comp_(comp) {
        assert(keys_.size() == values_.size());
        if (keys_.size() != values_.size()) {
            const size_type n = std::min(keys_.size(), values_.size());
            keys_.erase(keys_.begin() + static_cast<difference_type>(n), keys_.end());
            values_.erase(values_.begin() + static_cast<difference_type>(n), values_.end());
        }
        assert_sorted_unique_();
    }

    template <std::input_iterator InputIt>
    FlatMap(sorted_unique_t, InputIt first, InputIt last, const Compare& comp = Compare())
        : comp_(comp) {
        if constexpr (std::sized_sentinel_for<InputIt, InputIt> || std::forward_iterator<InputIt>) {
            const auto dist = std::ranges::distance(first, last);
            if (dist > 0) {
                const auto count = static_cast<size_type>(dist);
                keys_.reserve(count);
                values_.reserve(count);
            }
        }
        for (; first != last; ++first) {
            value_type elem(*first);
            keys_.push_back(std::move(elem.first));
            InsertRollbackGuard guard{keys_, values_, keys_.size() - 1u};
            values_.push_back(std::move(elem.second));
            guard.committed = true;
        }
        assert_sorted_unique_();
    }

    template <std::input_iterator InputIt>
    FlatMap(InputIt first, InputIt last, const Compare& comp = Compare()) : comp_(comp) {
        assign_unsorted_range_(first, last);
    }

    FlatMap(std::initializer_list<value_type> init, const Compare& comp = Compare()) : comp_(comp) {
        assign_unsorted_range_(init.begin(), init.end());
    }

    FlatMap& operator=(std::initializer_list<value_type> init) {
        FlatMap tmp(init, comp_);
        *this = std::move(tmp);
        return *this;
    }

    [[nodiscard]] const key_container_type& keys() const noexcept { return keys_; }
    [[nodiscard]] const mapped_container_type& values() const noexcept { return values_; }
    [[nodiscard]] key_compare key_comp() const { return comp_; }
    [[nodiscard]] value_compare value_comp() const { return value_compare(comp_); }

    [[nodiscard]] iterator begin() noexcept { return iterator(keys_.data(), values_.data()); }
    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator(keys_.data(), values_.data());
    }
    [[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }

    [[nodiscard]] iterator end() noexcept { return iter_at_(keys_.size()); }
    [[nodiscard]] const_iterator end() const noexcept { return citer_at_(keys_.size()); }
    [[nodiscard]] const_iterator cend() const noexcept { return end(); }

    [[nodiscard]] reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator(end());
    }
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept { return rbegin(); }

    [[nodiscard]] reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
    [[nodiscard]] const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator(begin());
    }
    [[nodiscard]] const_reverse_iterator crend() const noexcept { return rend(); }

    [[nodiscard]] bool empty() const noexcept { return keys_.empty(); }
    [[nodiscard]] size_type size() const noexcept { return keys_.size(); }
    [[nodiscard]] size_type max_size() const noexcept {
        return std::min(keys_.max_size(), values_.max_size());
    }

    void reserve(size_type cap) {
        keys_.reserve(cap);
        values_.reserve(cap);
    }

    void shrink_to_fit() {
        keys_.shrink_to_fit();
        values_.shrink_to_fit();
    }

    void clear() noexcept {
        keys_.clear();
        values_.clear();
    }

    void swap(FlatMap& other) noexcept(std::is_nothrow_swappable_v<Compare>) {
        using std::swap;
        keys_.swap(other.keys_);
        values_.swap(other.values_);
        swap(comp_, other.comp_);
    }

    friend void swap(FlatMap& a, FlatMap& b) noexcept(noexcept(a.swap(b))) { a.swap(b); }

    [[nodiscard]] T& at(const Key& key) {
        const auto it = find(key);
        if (it == end()) {
            throw std::out_of_range("winter::FlatMap::at");
        }
        return it->second;
    }

    [[nodiscard]] const T& at(const Key& key) const {
        const auto it = find(key);
        if (it == end()) {
            throw std::out_of_range("winter::FlatMap::at");
        }
        return it->second;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] T& at(const K& key) {
        const auto it = find(key);
        if (it == end()) {
            throw std::out_of_range("winter::FlatMap::at");
        }
        return it->second;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const T& at(const K& key) const {
        const auto it = find(key);
        if (it == end()) {
            throw std::out_of_range("winter::FlatMap::at");
        }
        return it->second;
    }

    // operator[]: non-const lvalue Key& binds here (const Key&) and is ALWAYS copied, never moved.
    T& operator[](const Key& key) { return try_emplace(key).first->second; }

    T& operator[](Key&& key) { return try_emplace(std::move(key)).first->second; }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K> && std::is_constructible_v<Key, K&&>
    T& operator[](K&& key) {
        return try_emplace(std::forward<K>(key)).first->second;
    }

    [[nodiscard]] iterator lower_bound(const Key& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return iter_at_(lower_bound_idx_(key));
    }

    [[nodiscard]] const_iterator lower_bound(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return citer_at_(lower_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] iterator lower_bound(const K& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return iter_at_(lower_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator lower_bound(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return citer_at_(lower_bound_idx_(key));
    }

    [[nodiscard]] iterator upper_bound(const Key& key) noexcept(
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return iter_at_(upper_bound_idx_(key));
    }

    [[nodiscard]] const_iterator upper_bound(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return citer_at_(upper_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] iterator upper_bound(const K& key) noexcept(
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return iter_at_(upper_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator upper_bound(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return citer_at_(upper_bound_idx_(key));
    }

    [[nodiscard]] std::pair<iterator, iterator> equal_range(const Key& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {iter_at_(idx), iter_at_(next)};
    }

    [[nodiscard]] std::pair<const_iterator, const_iterator> equal_range(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {citer_at_(idx), citer_at_(next)};
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] std::pair<iterator, iterator> equal_range(const K& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {iter_at_(idx), iter_at_(next)};
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] std::pair<const_iterator, const_iterator> equal_range(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {citer_at_(idx), citer_at_(next)};
    }

    [[nodiscard]] iterator find(const Key& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return iter_at_(idx);
        }
        return end();
    }

    [[nodiscard]] const_iterator find(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return citer_at_(idx);
        }
        return end();
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] iterator find(const K& key) noexcept(
        noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
        noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return iter_at_(idx);
        }
        return end();
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator find(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return citer_at_(idx);
        }
        return end();
    }

    [[nodiscard]] bool contains(const Key& key) const noexcept(noexcept(find(key))) {
        return find(key) != end();
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] bool contains(const K& key) const noexcept(noexcept(find(key))) {
        return find(key) != end();
    }

    [[nodiscard]] size_type count(const Key& key) const noexcept(noexcept(find(key))) {
        return contains(key) ? 1u : 0u;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] size_type count(const K& key) const noexcept(noexcept(find(key))) {
        return contains(key) ? 1u : 0u;
    }

    // Modifiers: try_emplace (strictly copies non-const Key& lvalues, only moves explicit Key&&).
    template <class... Args>
    std::pair<iterator, bool> try_emplace(const Key& key, Args&&... args) {
        return try_emplace_impl_(key, std::forward<Args>(args)...);
    }

    template <class... Args>
    std::pair<iterator, bool> try_emplace(Key&& key, Args&&... args) {
        return try_emplace_impl_(std::move(key), std::forward<Args>(args)...);
    }

    template <class K, class... Args>
        requires detail::TransparentComparable<Compare, Key, K> &&
                 (!std::is_convertible_v<K&&, iterator>) &&
                 (!std::is_convertible_v<K&&, const_iterator>) &&
                 std::is_constructible_v<Key, K&&>
    std::pair<iterator, bool> try_emplace(K&& key, Args&&... args) {
        return try_emplace_impl_(std::forward<K>(key), std::forward<Args>(args)...);
    }

    template <class... Args>
    iterator try_emplace(const_iterator, const Key& key, Args&&... args) {
        return try_emplace(key, std::forward<Args>(args)...).first;
    }

    template <class... Args>
    iterator try_emplace(const_iterator, Key&& key, Args&&... args) {
        return try_emplace(std::move(key), std::forward<Args>(args)...).first;
    }

    template <class K, class... Args>
        requires detail::TransparentComparable<Compare, Key, K> && std::is_constructible_v<Key, K&&>
    iterator try_emplace(const_iterator, K&& key, Args&&... args) {
        return try_emplace_impl_(std::forward<K>(key), std::forward<Args>(args)...).first;
    }

    template <class M = T>
    std::pair<iterator, bool> insert_or_assign(const Key& key, M&& obj) {
        return insert_or_assign_impl_(key, std::forward<M>(obj));
    }

    template <class M = T>
    std::pair<iterator, bool> insert_or_assign(Key&& key, M&& obj) {
        return insert_or_assign_impl_(std::move(key), std::forward<M>(obj));
    }

    template <class K, class M = T>
        requires detail::TransparentComparable<Compare, Key, K> &&
                 std::is_constructible_v<Key, K&&> && std::is_assignable_v<T&, M&&> &&
                 std::is_constructible_v<T, M&&>
    std::pair<iterator, bool> insert_or_assign(K&& key, M&& obj) {
        return insert_or_assign_impl_(std::forward<K>(key), std::forward<M>(obj));
    }

    template <class... Args>
    std::pair<iterator, bool> emplace(Args&&... args) {
        if constexpr (sizeof...(Args) == 2u) {
            return emplace_two_(std::forward<Args>(args)...);
        } else {
            value_type elem(std::forward<Args>(args)...);
            return try_emplace_impl_(std::move(elem.first), std::move(elem.second));
        }
    }

    template <class... Args>
    iterator emplace_hint(const_iterator, Args&&... args) {
        return emplace(std::forward<Args>(args)...).first;
    }

    std::pair<iterator, bool> insert(const value_type& value) {
        return try_emplace_impl_(value.first, value.second);
    }

    std::pair<iterator, bool> insert(value_type&& value) {
        return try_emplace_impl_(std::move(value.first), std::move(value.second));
    }

    template <class P>
        requires (!std::same_as<std::remove_cvref_t<P>, value_type>) &&
                 std::is_constructible_v<value_type, P&&>
    std::pair<iterator, bool> insert(P&& value) {
        value_type elem(std::forward<P>(value));
        return try_emplace_impl_(std::move(elem.first), std::move(elem.second));
    }

    iterator insert(const_iterator, const value_type& value) { return insert(value).first; }

    iterator insert(const_iterator, value_type&& value) {
        return insert(std::move(value)).first;
    }

    template <std::input_iterator InputIt>
    void insert(InputIt first, InputIt last) {
        if (empty()) {
            assign_unsorted_range_(first, last);
            return;
        }
        for (; first != last; ++first) {
            emplace(*first);
        }
    }

    void insert(std::initializer_list<value_type> ilist) { insert(ilist.begin(), ilist.end()); }

    iterator erase(iterator pos) { return erase(const_iterator(pos)); }

    iterator erase(const_iterator pos) {
        const size_type idx = index_of_(pos);
#ifndef NDEBUG
        assert(idx < keys_.size());
#endif
        SyncClearGuard guard{keys_, values_};
        keys_.erase(keys_.begin() + static_cast<difference_type>(idx));
        values_.erase(values_.begin() + static_cast<difference_type>(idx));
        guard.committed = true;
        return iter_at_(idx);
    }

    iterator erase(const_iterator first, const_iterator last) {
        const size_type idx0 = index_of_(first);
        const size_type idx1 = index_of_(last);
#ifndef NDEBUG
        assert(idx0 <= idx1 && idx1 <= keys_.size());
#endif
        if (idx0 == idx1) {
            return iter_at_(idx0);
        }
        SyncClearGuard guard{keys_, values_};
        keys_.erase(keys_.begin() + static_cast<difference_type>(idx0),
                    keys_.begin() + static_cast<difference_type>(idx1));
        values_.erase(values_.begin() + static_cast<difference_type>(idx0),
                      values_.begin() + static_cast<difference_type>(idx1));
        guard.committed = true;
        return iter_at_(idx0);
    }

    size_type erase(const Key& key) {
        const auto it = find(key);
        if (it == end()) {
            return 0u;
        }
        erase(it);
        return 1u;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K> &&
                 detail::TransparentEraseKey<const K&, iterator, const_iterator>
    size_type erase(const K& key) {
        const auto it = find(key);
        if (it == end()) {
            return 0u;
        }
        erase(it);
        return 1u;
    }

    [[nodiscard]] friend bool operator==(const FlatMap& lhs, const FlatMap& rhs) {
        return lhs.keys_ == rhs.keys_ && lhs.values_ == rhs.values_;
    }

    template <class K2, class T2, class C2, class Pred>
    friend typename FlatMap<K2, T2, C2>::size_type erase_if(FlatMap<K2, T2, C2>& m, Pred pred);

  private:
    struct InsertRollbackGuard {
        std::vector<Key>& keys;
        std::vector<T>& values;
        size_type idx;
        bool committed = false;

        ~InsertRollbackGuard() noexcept {
            if (!committed) {
                if constexpr (std::is_nothrow_move_assignable_v<Key>) {
                    if (keys.size() == values.size() + 1u && idx < keys.size()) {
                        keys.erase(keys.begin() + static_cast<difference_type>(idx));
                        return;
                    }
                }
                keys.clear();
                values.clear();
            }
        }
    };

    struct SyncClearGuard {
        std::vector<Key>& keys;
        std::vector<T>& values;
        bool committed = false;

        ~SyncClearGuard() noexcept {
            if (!committed) {
                keys.clear();
                values.clear();
            }
        }
    };

    [[nodiscard]] iterator iter_at_(size_type idx) noexcept {
        if (idx == 0u) {
            return iterator(keys_.data(), values_.data());
        }
        return iterator(keys_.data() + idx, values_.data() + idx);
    }

    [[nodiscard]] const_iterator citer_at_(size_type idx) const noexcept {
        if (idx == 0u) {
            return const_iterator(keys_.data(), values_.data());
        }
        return const_iterator(keys_.data() + idx, values_.data() + idx);
    }

    [[nodiscard]] size_type index_of_(const_iterator pos) const noexcept {
        if (pos.key_ == keys_.data()) {
            return 0u;
        }
        return static_cast<size_type>(pos.key_ - keys_.data());
    }

    template <class K>
    [[nodiscard]] size_type lower_bound_idx_(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        size_type lo = 0u;
        size_type len = keys_.size();
        const Key* const data = keys_.data();
        while (len > 0u) {
            const size_type half = len >> 1u;
            const size_type mid = lo + half;
            if (comp_(data[mid], key)) {
                lo = mid + 1u;
                len -= half + 1u;
            } else {
                len = half;
            }
        }
        return lo;
    }

    template <class K>
    [[nodiscard]] size_type upper_bound_idx_(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        size_type lo = 0u;
        size_type len = keys_.size();
        const Key* const data = keys_.data();
        while (len > 0u) {
            const size_type half = len >> 1u;
            const size_type mid = lo + half;
            if (comp_(key, data[mid])) {
                len = half;
            } else {
                lo = mid + 1u;
                len -= half + 1u;
            }
        }
        return lo;
    }

    void assert_sorted_unique_() const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(),
                                                         std::declval<const Key&>()))) {
#ifndef NDEBUG
        for (size_type i = 1u; i < keys_.size(); ++i) {
            assert(comp_(keys_[i - 1u], keys_[i]) && !comp_(keys_[i], keys_[i - 1u]) &&
                   "sorted_unique requires strictly ascending, unique keys");
        }
#endif
    }

    template <class K, class... Args>
    std::pair<iterator, bool> try_emplace_impl_(K&& key, Args&&... args) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(std::as_const(key), keys_[idx])) {
            return {iter_at_(idx), false};
        }
        // CRITICAL: Materialize key (and value when movable with args) BEFORE mutating keys_
        // to eliminate self-/cross-vector aliasing UAF and shift corruption while preserving
        // lvalue-ness (std::forward<K>(key) NEVER steals non-const lvalues).
        Key new_key(std::forward<K>(key));
        if constexpr (sizeof...(Args) > 0u && std::is_move_constructible_v<T>) {
            T new_val(std::forward<Args>(args)...);
            keys_.emplace(keys_.begin() + static_cast<difference_type>(idx), std::move(new_key));
            InsertRollbackGuard guard{keys_, values_, idx};
            values_.emplace(values_.begin() + static_cast<difference_type>(idx),
                            std::move(new_val));
            guard.committed = true;
        } else {
            keys_.emplace(keys_.begin() + static_cast<difference_type>(idx), std::move(new_key));
            InsertRollbackGuard guard{keys_, values_, idx};
            values_.emplace(values_.begin() + static_cast<difference_type>(idx),
                            std::forward<Args>(args)...);
            guard.committed = true;
        }
        return {iter_at_(idx), true};
    }

    template <class K, class M>
    std::pair<iterator, bool> insert_or_assign_impl_(K&& key, M&& obj) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(std::as_const(key), keys_[idx])) {
            values_[idx] = std::forward<M>(obj);
            return {iter_at_(idx), false};
        }
        Key new_key(std::forward<K>(key));
        if constexpr (std::is_move_constructible_v<T>) {
            T new_val(std::forward<M>(obj));
            keys_.emplace(keys_.begin() + static_cast<difference_type>(idx), std::move(new_key));
            InsertRollbackGuard guard{keys_, values_, idx};
            values_.emplace(values_.begin() + static_cast<difference_type>(idx),
                            std::move(new_val));
            guard.committed = true;
        } else {
            keys_.emplace(keys_.begin() + static_cast<difference_type>(idx), std::move(new_key));
            InsertRollbackGuard guard{keys_, values_, idx};
            values_.emplace(values_.begin() + static_cast<difference_type>(idx),
                            std::forward<M>(obj));
            guard.committed = true;
        }
        return {iter_at_(idx), true};
    }

    template <class K, class V>
    std::pair<iterator, bool> emplace_two_(K&& k, V&& v) {
        if constexpr (std::same_as<std::remove_cvref_t<K>, Key> &&
                      std::is_constructible_v<T, V&&>) {
            return try_emplace_impl_(std::forward<K>(k), std::forward<V>(v));
        } else if constexpr (detail::TransparentComparable<Compare, Key, K> &&
                             std::is_constructible_v<Key, K&&> &&
                             std::is_constructible_v<T, V&&>) {
            return try_emplace_impl_(std::forward<K>(k), std::forward<V>(v));
        } else {
            value_type elem(std::forward<K>(k), std::forward<V>(v));
            return try_emplace_impl_(std::move(elem.first), std::move(elem.second));
        }
    }

    template <std::input_iterator InputIt>
    void assign_unsorted_range_(InputIt first, InputIt last) {
        std::vector<value_type> staging;
        if constexpr (std::sized_sentinel_for<InputIt, InputIt> || std::forward_iterator<InputIt>) {
            const auto dist = std::ranges::distance(first, last);
            if (dist > 0) {
                staging.reserve(static_cast<size_type>(dist));
            }
        }
        for (; first != last; ++first) {
            staging.emplace_back(*first);
        }
        if (staging.empty()) {
            return;
        }
        std::stable_sort(staging.begin(), staging.end(),
                         [this](const value_type& a, const value_type& b) {
                             return comp_(a.first, b.first);
                         });
        keys_.reserve(staging.size());
        values_.reserve(staging.size());
        for (auto& elem : staging) {
            if (!keys_.empty() && !comp_(keys_.back(), elem.first)) {
                continue; // First-wins duplicate resolution, matching std::map.
            }
            keys_.push_back(std::move(elem.first));
            InsertRollbackGuard guard{keys_, values_, keys_.size() - 1u};
            values_.push_back(std::move(elem.second));
            guard.committed = true;
        }
    }

    template <class Pred>
    size_type erase_if_impl_(Pred& pred) {
        const size_type n = keys_.size();
        size_type write = 0u;
        size_type read = 0u;
        struct CompactGuard {
            std::vector<Key>& keys;
            std::vector<T>& values;
            size_type& write_idx;
            size_type& read_idx;
            bool committed = false;

            ~CompactGuard() noexcept {
                if (!committed && write_idx != read_idx) {
                    keys.clear();
                    values.clear();
                }
            }
        };
        CompactGuard guard{keys_, values_, write, read};
        for (; read < n; ++read) {
            if (!pred(reference{keys_[read], values_[read]})) {
                if (write != read) {
                    keys_[write] = std::move(keys_[read]);
                    values_[write] = std::move(values_[read]);
                }
                ++write;
            }
        }
        const size_type erased = n - write;
        if (write < n) {
            SyncClearGuard trim_guard{keys_, values_};
            keys_.erase(keys_.begin() + static_cast<difference_type>(write), keys_.end());
            values_.erase(values_.begin() + static_cast<difference_type>(write), values_.end());
            trim_guard.committed = true;
        }
        guard.committed = true;
        return erased;
    }

    std::vector<Key> keys_{};
    std::vector<T> values_{};
    [[no_unique_address]] Compare comp_{};
};

template <class Key, class T, class Compare, class Pred>
typename FlatMap<Key, T, Compare>::size_type erase_if(FlatMap<Key, T, Compare>& m, Pred pred) {
    return m.erase_if_impl_(pred);
}

// Sorted contiguous unique-key set.
// Replaces libstdc++ flat_set so host tests and Switch builds run identical container code.
template <class Key, class Compare = std::less<Key>>
class FlatSet {
    static_assert(!std::is_same_v<Key, bool>,
                  "winter::FlatSet does not support bool keys; use std::uint8_t");

  public:
    using key_type = Key;
    using value_type = Key;
    using key_compare = Compare;
    using value_compare = Compare;
    using container_type = std::vector<Key>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = const Key&;
    using const_reference = const Key&;
    using const_iterator = typename std::vector<Key>::const_iterator;
    using iterator = const_iterator;
    using const_reverse_iterator = typename std::vector<Key>::const_reverse_iterator;
    using reverse_iterator = const_reverse_iterator;

    FlatSet() = default;

    explicit FlatSet(const Compare& comp) : comp_(comp) {}

    FlatSet(const FlatSet&) = default;

    FlatSet(FlatSet&& other) noexcept(std::is_nothrow_move_constructible_v<Compare>)
        : keys_(std::move(other.keys_)), comp_(std::move(other.comp_)) {
        other.keys_.clear();
    }

    FlatSet& operator=(const FlatSet&) = default;

    FlatSet& operator=(FlatSet&& other) noexcept(std::is_nothrow_move_assignable_v<Compare>) {
        if (this != &other) {
            keys_ = std::move(other.keys_);
            comp_ = std::move(other.comp_);
            other.keys_.clear();
        }
        return *this;
    }

    FlatSet(sorted_unique_t, std::vector<Key> keys, const Compare& comp = Compare())
        : keys_(std::move(keys)), comp_(comp) {
        assert_sorted_unique_();
    }

    template <std::input_iterator InputIt>
    FlatSet(sorted_unique_t, InputIt first, InputIt last, const Compare& comp = Compare())
        : comp_(comp) {
        append_range_(first, last);
        assert_sorted_unique_();
    }

    template <std::input_iterator InputIt>
    FlatSet(InputIt first, InputIt last, const Compare& comp = Compare()) : comp_(comp) {
        append_range_(first, last);
        sort_and_unique_();
    }

    FlatSet(std::initializer_list<Key> init, const Compare& comp = Compare())
        : keys_(init), comp_(comp) {
        sort_and_unique_();
    }

    FlatSet& operator=(std::initializer_list<Key> init) {
        FlatSet tmp(init, comp_);
        *this = std::move(tmp);
        return *this;
    }

    [[nodiscard]] const container_type& keys() const noexcept { return keys_; }
    [[nodiscard]] key_compare key_comp() const { return comp_; }
    [[nodiscard]] value_compare value_comp() const { return comp_; }

    [[nodiscard]] const_iterator begin() const noexcept { return keys_.cbegin(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return keys_.cbegin(); }
    [[nodiscard]] const_iterator end() const noexcept { return keys_.cend(); }
    [[nodiscard]] const_iterator cend() const noexcept { return keys_.cend(); }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept { return keys_.crbegin(); }
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept { return keys_.crbegin(); }
    [[nodiscard]] const_reverse_iterator rend() const noexcept { return keys_.crend(); }
    [[nodiscard]] const_reverse_iterator crend() const noexcept { return keys_.crend(); }

    [[nodiscard]] bool empty() const noexcept { return keys_.empty(); }
    [[nodiscard]] size_type size() const noexcept { return keys_.size(); }
    [[nodiscard]] size_type max_size() const noexcept { return keys_.max_size(); }

    void reserve(size_type cap) { keys_.reserve(cap); }
    void shrink_to_fit() { keys_.shrink_to_fit(); }
    void clear() noexcept { keys_.clear(); }

    void swap(FlatSet& other) noexcept(std::is_nothrow_swappable_v<Compare>) {
        using std::swap;
        keys_.swap(other.keys_);
        swap(comp_, other.comp_);
    }

    friend void swap(FlatSet& a, FlatSet& b) noexcept(noexcept(a.swap(b))) { a.swap(b); }

    [[nodiscard]] const_iterator lower_bound(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return keys_.cbegin() + static_cast<difference_type>(lower_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator lower_bound(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        return keys_.cbegin() + static_cast<difference_type>(lower_bound_idx_(key));
    }

    [[nodiscard]] const_iterator upper_bound(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return keys_.cbegin() + static_cast<difference_type>(upper_bound_idx_(key));
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator upper_bound(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        return keys_.cbegin() + static_cast<difference_type>(upper_bound_idx_(key));
    }

    [[nodiscard]] std::pair<const_iterator, const_iterator> equal_range(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {keys_.cbegin() + static_cast<difference_type>(idx),
                keys_.cbegin() + static_cast<difference_type>(next)};
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] std::pair<const_iterator, const_iterator> equal_range(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        const size_type next = (idx < keys_.size() && !comp_(key, keys_[idx])) ? (idx + 1u) : idx;
        return {keys_.cbegin() + static_cast<difference_type>(idx),
                keys_.cbegin() + static_cast<difference_type>(next)};
    }

    [[nodiscard]] const_iterator find(const Key& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return keys_.cbegin() + static_cast<difference_type>(idx);
        }
        return keys_.cend();
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] const_iterator find(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key)) &&
                 noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(key, keys_[idx])) {
            return keys_.cbegin() + static_cast<difference_type>(idx);
        }
        return keys_.cend();
    }

    [[nodiscard]] bool contains(const Key& key) const noexcept(noexcept(find(key))) {
        return find(key) != end();
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] bool contains(const K& key) const noexcept(noexcept(find(key))) {
        return find(key) != end();
    }

    [[nodiscard]] size_type count(const Key& key) const noexcept(noexcept(find(key))) {
        return contains(key) ? 1u : 0u;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K>
    [[nodiscard]] size_type count(const K& key) const noexcept(noexcept(find(key))) {
        return contains(key) ? 1u : 0u;
    }

    // Modifiers: non-const lvalue Key& binds to const Key& and is NEVER moved from.
    std::pair<iterator, bool> insert(const Key& key) { return insert_impl_(key); }

    std::pair<iterator, bool> insert(Key&& key) { return insert_impl_(std::move(key)); }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K> && std::is_constructible_v<Key, K&&>
    std::pair<iterator, bool> insert(K&& key) {
        return insert_impl_(std::forward<K>(key));
    }

    iterator insert(const_iterator, const Key& key) { return insert(key).first; }

    iterator insert(const_iterator, Key&& key) { return insert(std::move(key)).first; }

    template <std::input_iterator InputIt>
    void insert(InputIt first, InputIt last) {
        if (empty()) {
            append_range_(first, last);
            sort_and_unique_();
            return;
        }
        for (; first != last; ++first) {
            insert(*first);
        }
    }

    void insert(std::initializer_list<Key> ilist) { insert(ilist.begin(), ilist.end()); }

    template <class... Args>
    std::pair<iterator, bool> emplace(Args&&... args) {
        if constexpr (sizeof...(Args) == 1u) {
            return emplace_one_(std::forward<Args>(args)...);
        } else {
            Key key(std::forward<Args>(args)...);
            return insert_impl_(std::move(key));
        }
    }

    template <class... Args>
    iterator emplace_hint(const_iterator, Args&&... args) {
        return emplace(std::forward<Args>(args)...).first;
    }

    iterator erase(const_iterator pos) { return keys_.erase(pos); }

    iterator erase(const_iterator first, const_iterator last) { return keys_.erase(first, last); }

    size_type erase(const Key& key) {
        const auto it = find(key);
        if (it == end()) {
            return 0u;
        }
        keys_.erase(it);
        return 1u;
    }

    template <class K>
        requires detail::TransparentComparable<Compare, Key, K> &&
                 (!std::is_convertible_v<const K&, const_iterator>)
    size_type erase(const K& key) {
        const auto it = find(key);
        if (it == end()) {
            return 0u;
        }
        keys_.erase(it);
        return 1u;
    }

    [[nodiscard]] friend bool operator==(const FlatSet& lhs, const FlatSet& rhs) {
        return lhs.keys_ == rhs.keys_;
    }

    template <class K2, class C2, class Pred>
    friend typename FlatSet<K2, C2>::size_type erase_if(FlatSet<K2, C2>& s, Pred pred);

  private:
    template <class K>
    [[nodiscard]] size_type lower_bound_idx_(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(), key))) {
        size_type lo = 0u;
        size_type len = keys_.size();
        const Key* const data = keys_.data();
        while (len > 0u) {
            const size_type half = len >> 1u;
            const size_type mid = lo + half;
            if (comp_(data[mid], key)) {
                lo = mid + 1u;
                len -= half + 1u;
            } else {
                len = half;
            }
        }
        return lo;
    }

    template <class K>
    [[nodiscard]] size_type upper_bound_idx_(const K& key) const
        noexcept(noexcept(std::declval<const Compare&>()(key, std::declval<const Key&>()))) {
        size_type lo = 0u;
        size_type len = keys_.size();
        const Key* const data = keys_.data();
        while (len > 0u) {
            const size_type half = len >> 1u;
            const size_type mid = lo + half;
            if (comp_(key, data[mid])) {
                len = half;
            } else {
                lo = mid + 1u;
                len -= half + 1u;
            }
        }
        return lo;
    }

    void assert_sorted_unique_() const
        noexcept(noexcept(std::declval<const Compare&>()(std::declval<const Key&>(),
                                                         std::declval<const Key&>()))) {
#ifndef NDEBUG
        for (size_type i = 1u; i < keys_.size(); ++i) {
            assert(comp_(keys_[i - 1u], keys_[i]) && !comp_(keys_[i], keys_[i - 1u]) &&
                   "sorted_unique requires strictly ascending, unique keys");
        }
#endif
    }

    template <std::input_iterator InputIt>
    void append_range_(InputIt first, InputIt last) {
        if constexpr (std::sized_sentinel_for<InputIt, InputIt> || std::forward_iterator<InputIt>) {
            const auto dist = std::ranges::distance(first, last);
            if (dist > 0) {
                keys_.reserve(keys_.size() + static_cast<size_type>(dist));
            }
        }
        for (; first != last; ++first) {
            keys_.emplace_back(*first);
        }
    }

    template <class K>
    std::pair<iterator, bool> insert_impl_(K&& key) {
        const size_type idx = lower_bound_idx_(key);
        if (idx < keys_.size() && !comp_(std::as_const(key), keys_[idx])) {
            return {keys_.cbegin() + static_cast<difference_type>(idx), false};
        }
        Key new_key(std::forward<K>(key));
        const auto inserted =
            keys_.emplace(keys_.begin() + static_cast<difference_type>(idx), std::move(new_key));
        return {const_iterator(inserted), true};
    }

    template <class Arg>
    std::pair<iterator, bool> emplace_one_(Arg&& arg) {
        if constexpr (std::same_as<std::remove_cvref_t<Arg>, Key>) {
            return insert_impl_(std::forward<Arg>(arg));
        } else if constexpr (detail::TransparentComparable<Compare, Key, Arg> &&
                             std::is_constructible_v<Key, Arg&&>) {
            return insert_impl_(std::forward<Arg>(arg));
        } else {
            Key key(std::forward<Arg>(arg));
            return insert_impl_(std::move(key));
        }
    }

    void sort_and_unique_() {
        std::stable_sort(keys_.begin(), keys_.end(), comp_);
        keys_.erase(std::unique(keys_.begin(), keys_.end(),
                                [this](const Key& a, const Key& b) {
                                    return !comp_(a, b) && !comp_(b, a);
                                }),
                    keys_.end());
    }

    template <class Pred>
    size_type erase_if_impl_(Pred& pred) {
        return std::erase_if(keys_, [&pred](const Key& k) -> bool {
            return static_cast<bool>(pred(k));
        });
    }

    std::vector<Key> keys_{};
    [[no_unique_address]] Compare comp_{};
};

template <class Key, class Compare, class Pred>
typename FlatSet<Key, Compare>::size_type erase_if(FlatSet<Key, Compare>& s, Pred pred) {
    return s.erase_if_impl_(pred);
}

} // namespace winter
