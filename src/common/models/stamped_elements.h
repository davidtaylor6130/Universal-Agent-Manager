#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace uam
{
	/// <summary>
	/// Identifies one version of the object that contains it, so a value derived from that object can be reused while
	/// the stamp is unchanged. Two live objects never share a stamp: a copy is a new object and takes a fresh one, a
	/// move carries the stamp with the content and leaves the source a fresh one. It takes no part in equality.
	/// </summary>
	class ChangeStamp
	{
	  public:
		ChangeStamp() noexcept : m_value(Next()) {}
		ChangeStamp(const ChangeStamp&) noexcept : m_value(Next()) {}
		ChangeStamp& operator=(const ChangeStamp&) noexcept { m_value = Next(); return *this; }
		ChangeStamp(ChangeStamp&& other) noexcept : m_value(std::exchange(other.m_value, Next())) {}
		ChangeStamp& operator=(ChangeStamp&& other) noexcept
		{
			if (this != &other) m_value = std::exchange(other.m_value, Next());
			return *this;
		}

		std::uint64_t value() const noexcept { return m_value; }
		void Touch() noexcept { m_value = Next(); }
		/// <summary>The newest stamp handed out: every later change takes a higher one.</summary>
		static std::uint64_t Latest() noexcept { return Counter().load(std::memory_order_relaxed); }

		friend bool operator==(const ChangeStamp&, const ChangeStamp&) noexcept { return true; }

	  private:
		static std::atomic<std::uint64_t>& Counter() noexcept
		{
			static std::atomic<std::uint64_t> counter{0};
			return counter;
		}
		static std::uint64_t Next() noexcept { return Counter().fetch_add(1, std::memory_order_relaxed) + 1; }

		std::uint64_t m_value;
	};

	/// <summary>
	/// A vector whose elements carry a ChangeStamp named change_stamp, so a reader can tell which elements may have
	/// changed without looking at their content. Every way to reach an element for writing (non-const element access,
	/// Edit, EditAll) stamps the elements it hands out first. Iterating and passing the list as a const vector only read:
	/// a loop that changes some elements takes each of those with Edit. Reading one element by its place through a
	/// non-const instance stamps it, which only costs recomputing what was derived from it.
	///
	/// What the type cannot see: a reference, pointer or iterator kept from an earlier access and written through after
	/// the stamp was read. Readers that cache by stamp therefore recompute recently stamped elements anyway and keep a
	/// periodic comparison of the rest.
	/// </summary>
	template <class T>
	class StampedElements
	{
	  public:
		using Items = std::vector<T>;
		using value_type = typename Items::value_type;
		using size_type = typename Items::size_type;
		using difference_type = typename Items::difference_type;
		using reference = typename Items::reference;
		using const_reference = typename Items::const_reference;
		/// Iterating reads, whoever holds the list: a loop over every chat must not count as a write to every chat.
		using iterator = typename Items::const_iterator;
		using const_iterator = typename Items::const_iterator;
		using reverse_iterator = typename Items::const_reverse_iterator;
		using const_reverse_iterator = typename Items::const_reverse_iterator;

		StampedElements() = default;
		/// Elements that arrive from outside may have been written without a stamp, so they are stamped here.
		StampedElements(Items items) : m_items(std::move(items)) { StampAll(); }
		StampedElements(std::initializer_list<T> items) : m_items(items) {}

		// Reading.
		const Items& items() const { return m_items; }
		operator const Items&() const { return m_items; }
		size_type size() const { return m_items.size(); }
		bool empty() const { return m_items.empty(); }
		size_type capacity() const { return m_items.capacity(); }
		size_type max_size() const { return m_items.max_size(); }
		const_reference operator[](size_type index) const { return m_items[index]; }
		const_reference at(size_type index) const { return m_items.at(index); }
		const_reference front() const { return m_items.front(); }
		const_reference back() const { return m_items.back(); }
		const T* data() const { return m_items.data(); }
		const_iterator begin() const { return m_items.begin(); }
		const_iterator end() const { return m_items.end(); }
		const_iterator cbegin() const { return m_items.cbegin(); }
		const_iterator cend() const { return m_items.cend(); }
		const_reverse_iterator rbegin() const { return m_items.rbegin(); }
		const_reverse_iterator rend() const { return m_items.rend(); }

		// Writing.
		/// <summary>The writable element behind a reference found by reading this list.</summary>
		T& Edit(const T& element) { return Stamped(const_cast<T&>(element)); }
		/// <summary>The plain vector, with every element stamped because any of them may be written.</summary>
		Items& EditAll() { StampAll(); return m_items; }
		/// <summary>Hands the plain vector to a function that only moves elements to other places; each keeps its stamp.</summary>
		template <class Rearrange> void Arrange(Rearrange&& rearrange) { rearrange(m_items); }
		operator Items() && { return std::move(m_items); }
		reference operator[](size_type index) { return Stamped(m_items[index]); }
		reference at(size_type index) { return Stamped(m_items.at(index)); }
		reference front() { return Stamped(m_items.front()); }
		reference back() { return Stamped(m_items.back()); }
		void push_back(const T& item) { m_items.push_back(item); }
		void push_back(T&& item) { m_items.push_back(std::move(item)); Stamped(m_items.back()); }
		template <class... Arguments> reference emplace_back(Arguments&&... arguments) { return Stamped(m_items.emplace_back(std::forward<Arguments>(arguments)...)); }
		void pop_back() { m_items.pop_back(); }
		void clear() { m_items.clear(); }
		void resize(size_type count) { m_items.resize(count); }
		void reserve(size_type count) { m_items.reserve(count); }
		void shrink_to_fit() { m_items.shrink_to_fit(); }
		template <class... Arguments> void assign(Arguments&&... arguments) { m_items.assign(std::forward<Arguments>(arguments)...); StampAll(); }
		iterator insert(const_iterator position, const T& item) { return m_items.insert(position, item); }
		iterator insert(const_iterator position, T&& item)
		{
			const typename Items::iterator inserted = m_items.insert(position, std::move(item));
			Stamped(*inserted);
			return inserted;
		}
		template <class Iterator> iterator insert(const_iterator position, Iterator first, Iterator last)
		{
			const size_type before = m_items.size();
			const typename Items::iterator inserted = m_items.insert(position, first, last);
			for (size_type index = 0; index < m_items.size() - before; ++index) Stamped(inserted[static_cast<difference_type>(index)]);
			return inserted;
		}
		iterator erase(const_iterator position) { return m_items.erase(position); }
		iterator erase(const_iterator first, const_iterator last) { return m_items.erase(first, last); }
		void swap(StampedElements& other) noexcept { m_items.swap(other.m_items); }
		void swap(Items& other) { m_items.swap(other); StampAll(); }

		/// <summary>Removes the elements the predicate accepts. The predicate reads; the elements it keeps are not stamped.</summary>
		template <class Predicate> size_type erase_if(Predicate predicate)
		{
			return std::erase_if(m_items, [&predicate](const T& item) { return static_cast<bool>(predicate(item)); });
		}

	  private:
		static T& Stamped(T& element)
		{
			element.change_stamp.Touch();
			return element;
		}
		void StampAll()
		{
			for (T& item : m_items) item.change_stamp.Touch();
		}

		Items m_items;
	};
} // namespace uam
