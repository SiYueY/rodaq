#include "plugin_manager_handle.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {
constexpr unsigned kMaxDepth = 64;
struct Depth;

struct Node {
  PeasPluginInfo * info;
  plugin::RegisteredInterface * entry;
  plugin::Module * module;
  plugin::PluginManifest manifest;
  const Depth * path;
};

/// Entries in depths_ remain stable until the activation has committed or rolled back.
struct Depth {
  const char * id = nullptr;
  const Depth * parent = nullptr;
  bool visiting = true;
  unsigned remaining = 0;
  std::string next;
};

// All allocations for the dependency plan precede the first load.
class ActivationPlan {
public:
  explicit ActivationPlan(plugin_manager_handle_t & manager) : manager_(manager) {}
  int32_t prepare(const char * id, unsigned depth = 0, const Depth * parent = nullptr) {
    if (depth > kMaxDepth) {
      return reject(parent, id, PLUGIN_DEPTH, "Dependency depth exceeds 64");
    }
    auto * info = peas_engine_get_plugin_info(manager_.engine.get(), id);
    if (!info) {
      return reject(parent, id, PLUGIN_MISSING, "Missing dependency");
    }
    // The engine owns discovery. Pin its identity, never the extension instance.
    auto & module = manager_.modules[id];
    if (!module.info) {
      module.info.reset(PEAS_PLUGIN_INFO(g_object_ref(info)));
    } else if (module.info.get() != info) {
      manager_.cleanup_only = true;
      return reject(parent, id, PLUGIN_LOAD, "Module identity changed during rescan");
    }
    if (module.committed && peas_plugin_info_is_loaded(info)) {
      return PLUGIN_OK;
    }
    auto [it, inserted] = depths_.try_emplace(id);
    auto & record = it->second;
    if (!inserted) {
      if (record.visiting) {
        return reject(parent, id, PLUGIN_CYCLE, "Dependency cycle");
      }
      if (depth + record.remaining > kMaxDepth) {
        return reject(parent, id, PLUGIN_DEPTH, "Dependency depth exceeds 64", nullptr, &record);
      }
      return PLUGIN_OK;
    }
    record.id = id;
    record.parent = parent;
    if (peas_plugin_info_is_loaded(info)) {
      manager_.cleanup_only = true;
      return reject(parent, id, PLUGIN_BUSY, "Uncommitted module still loaded");
    }
    if (module.live->load()) {
      return reject(parent, id, PLUGIN_BUSY, "Previous activation still has live instances");
    }
    auto manifest = plugin::read_manifest(info);
    auto status = manifest.validate(manager_.python);
    if (status) {
      return reject(parent, id, status, "Invalid metadata or disabled language", &manifest);
    }
    const auto rejected = manager_.rejected.find(id);
    if (rejected != manager_.rejected.end()) {
      return reject(parent, id, PLUGIN_LOAD, rejected->second.c_str(), &manifest);
    }
    auto role = manager_.interfaces.find(manifest.contract);
    if (role == manager_.interfaces.end()) {
      return reject(parent, id, PLUGIN_ABI, "Unregistered interface", &manifest);
    }
    const auto * contract = role->second.contract;
    if (contract->major_version != manifest.major || contract->minor_version < manifest.minor) {
      const auto message = "Requires " + std::to_string(manifest.major) + "." +
                           std::to_string(manifest.minor) + ", registered " +
                           std::to_string(contract->major_version) + "." +
                           std::to_string(contract->minor_version);
      return reject(parent, id, PLUGIN_ABI, message.c_str(), &manifest);
    }
    for (auto dep = peas_plugin_info_get_dependencies(info); dep && *dep; ++dep) {
      if (!plugin::valid_module_id(*dep)) {
        return reject(&record, *dep, PLUGIN_INVALID, "Invalid dependency ID");
      }
      status = prepare(*dep, depth + 1, &record);
      if (status) {
        return status;
      }
      const auto child = depths_.find(*dep);
      const unsigned length = 1 + (child == depths_.end() ? 0 : child->second.remaining);
      if (length > record.remaining) {
        record.remaining = length;
        record.next = *dep;
      }
    }
    record.visiting = false;
    order_.push_back({info, &role->second, &module, manifest, &record});
    return PLUGIN_OK;
  }

  int32_t commit() {
    try {
      for (auto & node : order_) {
        manager_.interface_id = node.manifest.contract;
        const auto status = load(node);
        if (status) {
          append_path(node.path->parent, node.manifest.id, &node.manifest);
          return rollback(status);
        }
      }
    } catch (...) {
      return rollback(manager_.fail(PLUGIN_EXCEPTION, "Activation exception"));
    }
    for (auto & node : order_) {
      node.module->committed = true;
    }
    return PLUGIN_OK;
  }

private:
  // Follow the incoming edge, even when an earlier visit cached a shorter path.
  // Each half is bounded separately. The first rejected edge can be number 65.
  void append_path(
      const Depth * parent, const char * id, const plugin::PluginManifest * manifest,
      const Depth * suffix = nullptr) noexcept {
    std::array<const char *, 2 * kMaxDepth + 2> path{};
    auto begin = path.begin() + kMaxDepth + 1;
    auto end = begin;
    *end++ = id;
    for (auto * item = parent; item; item = item->parent) {
      *--begin = item->id;
    }
    while (suffix && !suffix->next.empty()) {
      *end++ = suffix->next.c_str();
      const auto next = depths_.find(suffix->next);
      // A previously activated leaf has no entry in this plan.
      suffix = next == depths_.end() ? nullptr : &next->second;
    }

    auto * message = manager_.message;
    auto used = std::strlen(message);
    constexpr auto limit = sizeof(manager_.message) - 384;  // Reserve rollback space.
    std::size_t length = 0;
    for (auto it = begin; it != end; ++it) {
      length += std::strlen(*it) + 4;
    }
    if (used + length + 48 >= limit) {
      const char * last = *(end - 1);
      const auto size = std::strlen(last);
      auto head = size > 240 ? 110 : static_cast<int>(size);
      while (head > 0 && (static_cast<unsigned char>(last[head]) & 0xc0) == 0x80) {
        --head;
      }
      const char * tail = size > 240 ? last + size - 120 : "";
      while ((static_cast<unsigned char>(*tail) & 0xc0) == 0x80) {
        ++tail;
      }
      used += std::snprintf(
          message + used, limit - used, " at %.160s -> ... -> %.*s%s%s", *begin, head, last,
          size > 240 ? "..." : "", tail);
    } else {
      for (auto it = begin; it != end; ++it) {
        used +=
            std::snprintf(message + used, limit - used, "%s%s", it == begin ? " at " : " -> ", *it);
      }
    }
    if (manifest && manifest->versions_valid) {
      std::snprintf(message + used, limit - used, " (%u.%u)", manifest->major, manifest->minor);
    }
  }

  int32_t reject(
      const Depth * parent, const char * id, int32_t status, const char * reason,
      const plugin::PluginManifest * manifest = nullptr, const Depth * suffix = nullptr) {
    // No previous sibling can supply the identity of a missing dependency.
    manager_.interface_id = manifest ? manifest->contract : "";
    manager_.fail(status, reason);
    append_path(parent, id, manifest, suffix);
    return status;
  }

  int32_t load(Node & node) {
    auto * engine = manager_.engine.get();
    if (!peas_engine_load_plugin(engine, node.info)) {
      GError * error = nullptr;
      peas_plugin_info_is_available(node.info, &error);
      manager_.fail(PLUGIN_LOAD, error ? error->message : "Load failed");
      g_clear_error(&error);
      return PLUGIN_LOAD;
    }
    if (!peas_engine_provides_extension(engine, node.info, node.entry->type)) {
      return manager_.fail(PLUGIN_CONTRACT, "Advertised interface not provided");
    }
    if (!node.entry->shared) {
      return PLUGIN_OK;
    }
    auto * object = peas_extension_set_get_extension(node.entry->shared.get(), node.info);
    return manager_.inspect(object, *node.entry, *node.module, node.manifest);
  }
  int32_t rollback(int32_t status) noexcept {
    // Only uncommitted nodes appear in order_. Keep the first failure.
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
      bool ok = true;
      if (peas_plugin_info_is_loaded(it->info)) {
        ok = peas_engine_unload_plugin(manager_.engine.get(), it->info);
      }
      if (!ok || peas_plugin_info_is_loaded(it->info) || it->module->live->load()) {
        isolate(it->manifest.id);
      }
    }
    for (auto & pair : manager_.modules) {
      if (pair.second.committed && !peas_plugin_info_is_loaded(pair.second.info.get())) {
        pair.second.committed = false;
        isolate(pair.first.c_str());
      }
    }
    if (residual_) {
      const auto used = std::strlen(manager_.message);
      std::snprintf(
          manager_.message + used, sizeof(manager_.message) - used,
          "; rollback: %.240s (%zu affected)", residual_, residual_count_);
    }
    return status;
  }

  void isolate(const char * id) noexcept {
    manager_.cleanup_only = true;
    manager_.error.cleanup_only = 1;
    if (!residual_) {
      residual_ = id;
    }
    ++residual_count_;
  }
  const char * residual_ = nullptr;
  std::size_t residual_count_ = 0;
  plugin_manager_handle_t & manager_;
  std::unordered_map<std::string, Depth> depths_;
  std::vector<Node> order_;
};
}  // namespace
int32_t plugin_activate(plugin_manager_handle_t * m, const char * id) {
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("activate", id, false, [&]() -> int32_t {
    if (!id || !plugin::valid_module_id(id)) {
      return PLUGIN_INVALID;
    }
    m->locked = true;
    ActivationPlan plan(*m);
    const auto status = plan.prepare(id);
    return status ? status : plan.commit();
  });
}

int32_t plugin_deactivate(plugin_manager_handle_t * m, const char * id) {
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("deactivate", id, true, [&]() -> int32_t {
    if (!id || !plugin::valid_module_id(id)) {
      return PLUGIN_INVALID;
    }
    const auto root = m->modules.find(id);
    auto * info = root == m->modules.end() ? peas_engine_get_plugin_info(m->engine.get(), id)
                                           : root->second.info.get();
    if (!info) {
      return PLUGIN_MISSING;
    }
    // Snapshot the reverse edges before libpeas cascades the unload. No
    // allocation or additional dependency traversal is needed after the call.
    std::unordered_multimap<std::string_view, std::string_view> dependents;
    for (const auto & pair : m->modules) {
      if (pair.second.committed) {
        auto * entry = pair.second.info.get();
        for (auto dep = peas_plugin_info_get_dependencies(entry); dep && *dep; ++dep) {
          dependents.emplace(*dep, pair.first);
        }
      }
    }
    std::unordered_set<std::string_view> affected{id};
    std::vector<std::string_view> pending{id};
    while (!pending.empty()) {
      const auto range = dependents.equal_range(pending.back());
      pending.pop_back();
      for (auto it = range.first; it != range.second; ++it) {
        if (affected.insert(it->second).second) {
          pending.push_back(it->second);
        }
      }
    }
    const bool ok =
        !peas_plugin_info_is_loaded(info) || peas_engine_unload_plugin(m->engine.get(), info);
    const char * residual = nullptr;
    std::size_t affected_count = 0;
    for (auto & pair : m->modules) {
      auto * current = pair.second.info.get();
      const bool expected = affected.count(pair.first) != 0;
      const bool loaded = current && peas_plugin_info_is_loaded(current);
      if ((expected && loaded) || (!expected && pair.second.committed && !loaded)) {
        ++affected_count;
        if (!residual) {
          residual = pair.first.c_str();
        }
      }
      if (!loaded || expected) {
        pair.second.committed = false;
      }
    }
    if (!ok || residual || peas_plugin_info_is_loaded(info)) {
      m->cleanup_only = true;
      char reason[512]{};
      std::snprintf(
          reason, sizeof(reason), "Inconsistent unload at %.250s (%zu affected)",
          residual ? residual : id, affected_count);
      return m->fail(PLUGIN_FAILED, reason);
    }
    return PLUGIN_OK;
  });
}
