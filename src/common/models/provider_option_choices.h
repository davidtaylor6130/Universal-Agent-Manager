#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

/// <summary>
/// Provider options chosen for one chat, option id to value, ordered by id. A std::map in ChatSession would make moving
/// a chat able to throw on Windows, and publishing refreshed history swaps chats that must not fail half way.
/// </summary>
class ProviderOptionChoices
{
  public:
	using key_type = std::string;
	using mapped_type = std::string;
	using value_type = std::pair<std::string, std::string>;
	using iterator = std::vector<value_type>::iterator;
	using const_iterator = std::vector<value_type>::const_iterator;

	ProviderOptionChoices() = default;
	ProviderOptionChoices(const std::map<std::string, std::string>& choices) : m_choices(choices.begin(), choices.end()) {}

	bool empty() const noexcept { return m_choices.empty(); }
	std::size_t size() const noexcept { return m_choices.size(); }
	void clear() noexcept { m_choices.clear(); }
	iterator begin() noexcept { return m_choices.begin(); }
	iterator end() noexcept { return m_choices.end(); }
	const_iterator begin() const noexcept { return m_choices.begin(); }
	const_iterator end() const noexcept { return m_choices.end(); }

	iterator find(const std::string& id) { return m_choices.begin() + (std::as_const(*this).find(id) - m_choices.cbegin()); }
	const_iterator find(const std::string& id) const
	{
		const const_iterator place = LowerBound(id);
		return place != end() && place->first == id ? place : end();
	}
	const std::string& at(const std::string& id) const
	{
		const const_iterator found = find(id);
		if (found == end()) throw std::out_of_range("No choice is saved for this provider option.");
		return found->second;
	}
	std::string& operator[](const std::string& id)
	{
		const iterator place = m_choices.begin() + (LowerBound(id) - m_choices.cbegin());
		if (place != m_choices.end() && place->first == id) return place->second;
		return m_choices.emplace(place, id, std::string())->second;
	}
	iterator erase(const_iterator choice) { return m_choices.erase(choice); }
	std::size_t erase(const std::string& id)
	{
		const iterator found = find(id);
		if (found == end()) return 0;
		m_choices.erase(found);
		return 1;
	}

	friend bool operator==(const ProviderOptionChoices&, const ProviderOptionChoices&) = default;

  private:
	const_iterator LowerBound(const std::string& id) const
	{
		return std::lower_bound(m_choices.begin(), m_choices.end(), id, [](const value_type& choice, const std::string& wanted) { return choice.first < wanted; });
	}

	std::vector<value_type> m_choices;
};
