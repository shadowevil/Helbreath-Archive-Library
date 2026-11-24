#include "hba/mount_stack.h"

#include "durable_file.h" // detail::path_text: a layer's default name, never throwing on a name

#include <algorithm>
#include <format>
#include <unordered_set>
#include <utility>

namespace hb::hba
{

mount_stack::layer_id mount_stack::push(const std::filesystem::path& path, std::span<const std::uint8_t> key,
                                        std::string name)
{
	return insert(m_layers.size(), path, key, std::move(name));
}

mount_stack::layer_id mount_stack::push(archive source, std::string name)
{
	return insert_layer(m_layers.size(), std::move(source), std::move(name));
}

mount_stack::layer_id mount_stack::insert(std::size_t index, const std::filesystem::path& path,
                                          std::span<const std::uint8_t> key, std::string name)
{
	if (index > m_layers.size())
	{
		throw std::out_of_range(std::format("hba: mount stack index {} is past its {} layers", index, m_layers.size()));
	}
	archive source = archive::mount(path, key);
	source.verify_key(); // a wrong key is refused here, as the CLIs refuse it
	return insert_layer(index, std::move(source), name.empty() ? detail::path_text(path) : std::move(name));
}

mount_stack::layer_id mount_stack::insert(std::size_t index, archive source, std::string name)
{
	return insert_layer(index, std::move(source), std::move(name));
}

mount_stack::layer_id mount_stack::insert_layer(std::size_t index, archive source, std::string name)
{
	if (index > m_layers.size())
	{
		throw std::out_of_range(std::format("hba: mount stack index {} is past its {} layers", index, m_layers.size()));
	}
	auto added = std::make_unique<layer>(layer{std::move(source), {}});
	added->info.id = m_next_id++;
	added->info.name = std::move(name);
	added->info.source = &added->source;
	const layer_id id = added->info.id;
	m_layers.insert(m_layers.begin() + static_cast<std::ptrdiff_t>(index), std::move(added));
	return id;
}

bool mount_stack::remove(layer_id id)
{
	const auto it = std::ranges::find_if(m_layers, [id](const auto& held) { return held->info.id == id; });
	if (it == m_layers.end())
	{
		return false;
	}
	m_layers.erase(it); // the others keep their order
	return true;
}

std::vector<const mount_stack::layer_info*> mount_stack::layers() const
{
	std::vector<const layer_info*> out;
	out.reserve(m_layers.size());
	for (const auto& held : m_layers)
	{
		out.push_back(&held->info);
	}
	return out;
}

mount_stack::find_result mount_stack::find(std::string_view path) const
{
	for (std::size_t i = m_layers.size(); i-- > 0;)
	{
		const entry* item = m_layers[i]->source.find(path);
		if (item == nullptr)
		{
			continue;
		}
		return {item->type() == entry_type::whiteout ? find_kind::hidden_by_whiteout : find_kind::served,
		        &m_layers[i]->info, item};
	}
	return {};
}

const mount_stack::layer_info* mount_stack::which_layer(std::string_view path) const
{
	const find_result found = find(path);
	return found.kind == find_kind::served ? found.layer : nullptr;
}

std::vector<std::uint8_t> mount_stack::read(std::string_view path) const
{
	const find_result found = find(path);
	switch (found.kind)
	{
	case find_kind::served:
		return found.layer->source->materialize(path);
	case find_kind::hidden_by_whiteout:
		throw mount_not_found_error(std::format("'{}' is hidden by a whiteout in {}", path, found.layer->name));
	case find_kind::not_found:
	default:
		throw mount_not_found_error(std::format("'{}' not found", path));
	}
}

std::vector<mount_stack::listing> mount_stack::list() const
{
	// Decided at the highest layer that has the path: a whiteout there hides it, an entry serves it.
	std::unordered_set<std::string_view> seen;
	std::vector<listing> rows;
	for (std::size_t i = m_layers.size(); i-- > 0;)
	{
		for (const entry* item : m_layers[i]->source.entries())
		{
			if (!seen.insert(item->path).second)
			{
				continue;
			}
			if (item->type() != entry_type::whiteout)
			{
				rows.push_back({item->path, &m_layers[i]->info, item});
			}
		}
	}
	// std::string's ordering is char_traits<char>::compare, which compares as unsigned char: the
	// path bytes compared as unsigned bytes.
	std::ranges::sort(rows, [](const listing& a, const listing& b) { return a.path < b.path; });
	return rows;
}

} // namespace hb::hba
