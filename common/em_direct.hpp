/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include "common/utils.hpp"

#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/exception.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

/** @file em_direct.hpp
 *  @brief pldmd reads entity-manager (EM) configuration from EM itself,
 *         never through the ObjectMapper.
 *
 *  One GetManagedObjects call returns every configuration object with all
 *  its properties; the answer is kept as a map that is filled once and then
 *  updated from the payloads of EM's InterfacesAdded, InterfacesRemoved and
 *  PropertiesChanged signals. "Which objects carry interface X" and "what
 *  are the properties of Y" are read from it, instead of a synchronous
 *  GetSubTree and GetAll per object on the event loop while the
 *  ObjectMapper is still ingesting the tree at boot. The map is dropped, and
 *  read again, only when EM takes or loses its bus name or a signal cannot
 *  be applied (a property that was only invalidated, an unreadable payload).
 *
 *  There is no fallback: when EM cannot be reached the map is empty
 *  ("nothing configured"), and it is fetched again on the next EM signal or
 *  after the retry interval. A caller that acts on such an answer once
 *  checks Cache::reachable() and, when EM was not readable, registers its
 *  read with retryOnChange() instead of treating it as done.
 */
namespace pldm::utils::em_direct
{

constexpr auto emService = "xyz.openbmc_project.EntityManager";
constexpr auto emRootPath = "/xyz/openbmc_project/inventory";
/** @brief mctpreactor publishes the configured_by association on each MCTP
 *         endpoint object it configures. */
constexpr auto mctpReactorService = "xyz.openbmc_project.MCTPReactor";

/** @brief Whether @p path is below @p root (not @p root itself) and within
 *         @p depth elements of it, as the ObjectMapper decides; a trailing
 *         '/' of the root is ignored. */
inline bool below(const std::string& path, std::string_view root, int depth)
{
    while (root.ends_with('/'))
    {
        root.remove_suffix(1);
    }
    return path.size() > root.size() && path.starts_with(root) &&
           path[root.size()] == '/' &&
           (depth <= 0 ||
            std::ranges::count(std::string_view(path).substr(root.size()),
                               '/') <= depth);
}

/** @brief All interfaces of an object if it has any of @p selected, else
 *         none: the mapper selects by the filter but lists everything. An
 *         empty filter selects every object, as it does for the mapper. */
inline std::vector<std::string> allIfAny(
    const InterfaceMap& interfaces, const std::vector<std::string>& selected)
{
    if (!selected.empty() &&
        !std::ranges::any_of(selected, [&](const std::string& intf) {
            return interfaces.contains(intf);
        }))
    {
        return {};
    }
    auto names = interfaces | std::views::keys;
    return {names.begin(), names.end()};
}

/** @brief A copy of a service's managed objects (EM's by default),
 *         answering as the ObjectMapper would for them. */
class Snapshot
{
  public:
    explicit Snapshot(ObjectValueTree objects,
                      std::string service = emService) :
        objects(std::move(objects)), service(std::move(service))
    {}

    /** @brief GetSubTree: objects below @p root carrying one of @p ifaces,
     *         each with all its interfaces, under EM's service name. */
    GetSubTreeResponse subtree(const std::string& root, int depth,
                               const std::vector<std::string>& ifaces) const
    {
        GetSubTreeResponse response;
        for (const auto& [path, interfaces] : objects)
        {
            auto all = allIfAny(interfaces, ifaces);
            if (!all.empty() && below(path.str, root, depth))
            {
                response.emplace_back(
                    path.str,
                    MapperServiceMap{{ServiceName(service), std::move(all)}});
            }
        }
        return response;
    }

    /** @brief All interfaces of @p path if it has one of @p ifaces. */
    std::vector<std::string> implementedInterfaces(
        const std::string& path, const std::vector<std::string>& ifaces) const
    {
        auto it = objects.find(sdbusplus::object_path(path));
        return it == objects.end() ? std::vector<std::string>{}
                                   : allIfAny(it->second, ifaces);
    }

    /** @brief The properties of @p interface on @p path, or nullptr. */
    const PropertyMap* properties(const std::string& path,
                                  const std::string& interface) const
    {
        auto obj = objects.find(sdbusplus::object_path(path));
        if (obj == objects.end())
        {
            return nullptr;
        }
        auto intf = obj->second.find(interface);
        return intf == obj->second.end() ? nullptr : &intf->second;
    }

    bool hasObject(const std::string& path) const
    {
        return objects.contains(sdbusplus::object_path(path));
    }

    size_t size() const
    {
        return objects.size();
    }

    /** @brief InterfacesAdded: each interface of @p path is set to the
     *         properties given for it. */
    void addInterfaces(const std::string& path, InterfaceMap interfaces)
    {
        auto& object = objects[sdbusplus::object_path(path)];
        for (auto& [name, properties] : interfaces)
        {
            object[name] = std::move(properties);
        }
    }

    /** @brief InterfacesRemoved: an object without interfaces is gone. */
    void removeInterfaces(const std::string& path,
                          const std::vector<std::string>& names)
    {
        auto object = objects.find(sdbusplus::object_path(path));
        if (object == objects.end())
        {
            return;
        }
        for (const auto& name : names)
        {
            object->second.erase(name);
        }
        if (object->second.empty())
        {
            objects.erase(object);
        }
    }

    enum class Change
    {
        missing,   ///< the object or interface is not in the map
        unchanged, ///< every value given is the one the map has
        changed,
    };

    /** @brief Whether PropertiesChanged would alter an interface the
     *         snapshot has, no more. */
    Change wouldChange(const std::string& path, const std::string& interface,
                       const PropertyMap& changed) const
    {
        const auto* current = properties(path, interface);
        if (current == nullptr)
        {
            return Change::missing;
        }
        const bool same =
            std::ranges::all_of(changed, [&](const auto& property) {
                const auto have = current->find(property.first);
                return have != current->end() &&
                       have->second == property.second;
            });
        return same ? Change::unchanged : Change::changed;
    }

    /** @brief PropertiesChanged: the given properties of an interface the
     *         snapshot has. False when it has not, the change cannot be
     *         applied. */
    bool changeProperties(const std::string& path, const std::string& interface,
                          const PropertyMap& changed)
    {
        auto object = objects.find(sdbusplus::object_path(path));
        if (object == objects.end())
        {
            return false;
        }
        auto intf = object->second.find(interface);
        if (intf == object->second.end())
        {
            return false;
        }
        for (const auto& [name, value] : changed)
        {
            intf->second[name] = value;
        }
        return true;
    }

  private:
    ObjectValueTree objects;
    std::string service;
};

/** @brief The map of EM's objects, fetched on first use and then kept
 *         current from EM's signals. Never throws: a failed fetch gives an
 *         empty map and is not retried before the retry interval has
 *         passed, so the event loop is not made to wait for it again.
 *         Not thread safe: pldmd runs on one event loop and every caller is
 *         on it. */
class Cache
{
  public:
    using Fetcher = std::function<ObjectValueTree()>;
    using Clock = std::chrono::steady_clock;
    using Retries = std::vector<std::function<void()>>;

    explicit Cache(Fetcher fetcher,
                   std::chrono::milliseconds retryInterval =
                       std::chrono::milliseconds(1000),
                   std::function<void(const std::exception&)> onFailure = {}) :
        fetcher(std::move(fetcher)), retryInterval(retryInterval),
        onFailure(std::move(onFailure))
    {}

    /** @brief The objects as of the last signal: a reader holds it as it is
     *         and a later signal does not change it under the reader. */
    std::shared_ptr<const Snapshot> get()
    {
        return current();
    }

    /** @brief Whether entity-manager could be read; false means an empty
     *         answer is "unknown", not "nothing configured". It reports the
     *         state the last read left and does not start a read of its
     *         own, so it agrees with the answer the caller just received. */
    bool reachable()
    {
        if (fetchedAt == Clock::time_point{})
        {
            current();
        }
        return snapshot != nullptr;
    }

    /** @brief How many reads so far were answered "unknown" because no
     *         snapshot could be had. A caller compares it before and after
     *         its lookups: unlike reachable() it is not undone by another
     *         caller's successful read in between. */
    size_t unreadableReads() const
    {
        return unreadable;
    }

    /** @brief How many times EM changed (a signal was applied or the map
     *         was dropped). */
    size_t changeCount() const
    {
        return changes;
    }

    /** @brief Run @p retry once, the next time EM changes. */
    void onChange(std::function<void()> retry)
    {
        retries.push_back(std::move(retry));
    }

    /** @brief Drop the map: the next read fetches it again.
     *  @return the retries registered with onChange(), to be run now */
    Retries invalidate()
    {
        snapshot.reset();
        failed = false;
        fetchedAt = {};
        return changed();
    }

    /** @brief InterfacesAdded for @p path. Without a map there is nothing
     *         to update, the next fetch has it.
     *  @return the retries to be run now */
    Retries interfacesAdded(const std::string& path, InterfaceMap interfaces)
    {
        if (!snapshot)
        {
            return invalidate();
        }
        writable().addInterfaces(path, std::move(interfaces));
        return changed();
    }

    /** @brief InterfacesRemoved for @p path.
     *  @return the retries to be run now */
    Retries interfacesRemoved(const std::string& path,
                              const std::vector<std::string>& names)
    {
        if (!snapshot)
        {
            return invalidate();
        }
        writable().removeInterfaces(path, names);
        return changed();
    }

    /** @brief PropertiesChanged on @p interface of @p path. A property that
     *         was only invalidated, with no value, or one the map does not
     *         have cannot be applied: the map is read again. Values the map
     *         already has are no change: EM sends one such signal per
     *         property after InterfacesAdded, and none of them is a reason
     *         to run the retries again.
     *  @return the retries to be run now */
    Retries propertiesChanged(const std::string& path,
                              const std::string& interface,
                              const PropertyMap& changedProperties,
                              const std::vector<std::string>& invalidated)
    {
        if (!snapshot || !invalidated.empty())
        {
            return invalidate();
        }
        switch (snapshot->wouldChange(path, interface, changedProperties))
        {
            case Snapshot::Change::missing:
                return invalidate();
            case Snapshot::Change::unchanged:
                return {};
            case Snapshot::Change::changed:
                break;
        }
        writable().changeProperties(path, interface, changedProperties);
        return changed();
    }

    /** @brief The process-wide cache of EM's objects. */
    static Cache& instance()
    {
        static Cache cache(
            []() { return DBusHandler::getManagedObj(emService, emRootPath); },
            std::chrono::milliseconds(1000),
            [](const std::exception& e) {
                lg2::warning(
                    "Reading the configuration from entity-manager failed, error - {ERROR}; no configuration until it answers",
                    "ERROR", e);
            });
        return cache;
    }

  private:
    /** @brief EM changed. */
    Retries changed()
    {
        ++changes;
        return std::exchange(retries, {});
    }

    /** @brief The map, copied first if a reader still holds it. */
    Snapshot& writable()
    {
        if (snapshot.use_count() > 1)
        {
            snapshot = std::make_shared<Snapshot>(*snapshot);
        }
        return *snapshot;
    }

    /** @brief Fetch; a failure is reported and kept, the old map too. */
    bool fetch()
    {
        try
        {
            snapshot = std::make_shared<Snapshot>(fetcher());
            failed = false;
        }
        catch (const sdbusplus::exception_t& e)
        {
            failed = true;
            if (onFailure)
            {
                onFailure(e);
            }
        }
        // after the call, so a slow failure does not use up the interval
        fetchedAt = Clock::now();
        return !failed;
    }

    std::shared_ptr<const Snapshot> current()
    {
        static const auto none =
            std::make_shared<const Snapshot>(ObjectValueTree{});
        if (!snapshot && !(failed && Clock::now() - fetchedAt < retryInterval))
        {
            fetch();
        }
        if (!snapshot)
        {
            ++unreadable;
        }
        return snapshot ? snapshot : none;
    }

    Fetcher fetcher;
    std::chrono::milliseconds retryInterval;
    std::function<void(const std::exception&)> onFailure;
    std::shared_ptr<Snapshot> snapshot;
    Clock::time_point fetchedAt{};
    bool failed = false;
    size_t unreadable = 0;
    size_t changes = 0;
    Retries retries;
};

/** @brief Keep Cache::instance() current from EM's signals: add, remove and
 *         change what a signal carries, and drop it when EM takes or loses
 *         its bus name or a signal cannot be applied. Call once, on the bus
 *         the event loop dispatches. */
inline void watchChanges(sdbusplus::bus_t& bus)
{
    namespace rules = sdbusplus::bus::match::rules;

    static std::vector<sdbusplus::bus::match_t> matches;
    if (!matches.empty())
    {
        return;
    }
    auto run = [](Cache::Retries retries) {
        for (const auto& retry : retries)
        {
            retry();
        }
    };
    auto drop = [run](sdbusplus::message_t&) {
        run(Cache::instance().invalidate());
    };
    auto apply = [run](auto&& update) {
        try
        {
            run(update(Cache::instance()));
        }
        catch (const std::exception&)
        {
            run(Cache::instance().invalidate());
        }
    };
    auto added = [apply](sdbusplus::message_t& m) {
        apply([&m](Cache& cache) {
            sdbusplus::object_path path;
            InterfaceMap interfaces;
            m.read(path, interfaces);
            return cache.interfacesAdded(path.str, std::move(interfaces));
        });
    };
    auto removed = [apply](sdbusplus::message_t& m) {
        apply([&m](Cache& cache) {
            sdbusplus::object_path path;
            std::vector<std::string> names;
            m.read(path, names);
            return cache.interfacesRemoved(path.str, names);
        });
    };
    auto propertiesChanged = [apply](sdbusplus::message_t& m) {
        apply([&m](Cache& cache) {
            std::string interface;
            PropertyMap changedProperties;
            std::vector<std::string> invalidated;
            m.read(interface, changedProperties, invalidated);
            return cache.propertiesChanged(m.get_path(), interface,
                                           changedProperties, invalidated);
        });
    };
    const std::string sender = rules::sender(emService);
    matches.emplace_back(bus, sender + rules::interfacesAdded(emRootPath),
                         added);
    matches.emplace_back(bus, sender + rules::interfacesRemoved(emRootPath),
                         removed);
    matches.emplace_back(bus, rules::nameOwnerChanged(emService), drop);
    matches.emplace_back(
        bus,
        rules::type::signal() + sender +
            rules::interface("org.freedesktop.DBus.Properties") +
            rules::member("PropertiesChanged") +
            rules::path_namespace(emRootPath),
        propertiesChanged);
}

/** @brief Run @p retry once, after the next change of EM's configuration
 *         (or EM coming back): for a read that failed while EM could not be
 *         reached, see Cache::reachable(). */
inline void retryOnChange(std::function<void()> retry)
{
    Cache::instance().onChange(std::move(retry));
}

/** @brief Whether reading mctpreactor's association failed only for it not
 *         being published (yet), which is no error.
 *  @param[in] errorName - the D-Bus error name, may be null */
inline bool notPublishedYet(const char* errorName)
{
    const std::string_view name = errorName != nullptr ? errorName : "";
    return name == "org.freedesktop.DBus.Error.UnknownObject" ||
           name == "org.freedesktop.DBus.Error.UnknownInterface" ||
           name == "org.freedesktop.DBus.Error.InvalidArgs";
}

/** @brief The configured_by targets in @p value, an Associations property
 *         value, that are under @p subtree (to @p depth elements) and
 *         carry one of @p ifaceList in @p cache. */
inline GetAssociatedSubTreeResponse resolveConfiguredBy(
    const PropertyValue& value, const std::string& subtree, int depth,
    const std::vector<std::string>& ifaceList, Cache& cache)
{
    using Associations =
        std::vector<std::tuple<std::string, std::string, std::string>>;
    GetAssociatedSubTreeResponse response;
    const auto* associations = std::get_if<Associations>(&value);
    for (const auto& [forward, reverse, target] :
         associations ? *associations : Associations{})
    {
        (void)reverse;
        if (forward != "configured_by" || !below(target, subtree, depth))
        {
            continue;
        }
        auto implemented =
            cache.get()->implementedInterfaces(target, ifaceList);
        if (!implemented.empty())
        {
            response[target][std::string(emService)] = std::move(implemented);
        }
    }
    return response;
}

/** @brief The configuration objects the MCTP endpoint at @p endpointPath is
 *         configured_by: the association mctpreactor publishes on the
 *         endpoint is read from mctpreactor, the targets are resolved in
 *         the snapshot. Empty when there are none yet.
 *  @throw sdbusplus::exception::SdBusError when the association could not be
 *         read, other than for not being published (yet)
 *  @param[in] subtree - root the objects must be under, to @p depth elements
 *  @param[in] ifaceList - interfaces selecting the objects */
inline GetAssociatedSubTreeResponse configuredByTree(
    const std::string& endpointPath, const std::string& subtree, int depth,
    const std::vector<std::string>& ifaceList)
{
    PropertyValue value;
    try
    {
        auto& bus = DBusHandler::getBus();
        auto method =
            bus.new_method_call(mctpReactorService, endpointPath.c_str(),
                                "org.freedesktop.DBus.Properties", "Get");
        method.append("xyz.openbmc_project.Association.Definitions",
                      "Associations");
        value = bus.call(method, dbusTimeout).unpack<PropertyValue>();
    }
    catch (const sdbusplus::exception::SdBusError& e)
    {
        if (!notPublishedYet(e.name()))
        {
            throw;
        }
        return {};
    }
    return resolveConfiguredBy(value, subtree, depth, ifaceList,
                               Cache::instance());
}

} // namespace pldm::utils::em_direct
