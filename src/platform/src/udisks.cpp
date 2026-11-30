#include "nordend/platform/udisks.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <map>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/bus_loop.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kService = "org.freedesktop.UDisks2";
constexpr std::string_view kManagerPath = "/org/freedesktop/UDisks2";
constexpr std::string_view kBlock = "org.freedesktop.UDisks2.Block";
constexpr std::string_view kFilesystem = "org.freedesktop.UDisks2.Filesystem";
constexpr std::string_view kDrive = "org.freedesktop.UDisks2.Drive";
constexpr std::string_view kLoop = "org.freedesktop.UDisks2.Loop";
constexpr std::string_view kManager = "org.freedesktop.UDisks2.Manager";
constexpr std::string_view kManagerObject = "/org/freedesktop/UDisks2/Manager";
// A new loop device gets its Filesystem once udisks2 has probed it: try mounting that often.
constexpr std::chrono::milliseconds kProbeWait{100};
constexpr int kProbeTries = 40;
// Signals come in bursts (a disk plugged in: a dozen objects): read the objects once after.
constexpr std::chrono::milliseconds kSettle{150};

using Properties = std::map<std::string, sdbus::Variant>;
using Interfaces = std::map<std::string, Properties>;
using ManagedObjects = std::map<sdbus::ObjectPath, Interfaces>;

template <typename T>
T property(const Properties& properties, const char* name, T fallback = {}) {
    const auto it = properties.find(name);
    if (it == properties.end()) {
        return fallback;
    }
    try {
        return it->second.get<T>();
    } catch (const sdbus::Error&) {
        return fallback;  // another type than documented
    }
}

// "ay" byte strings (device names, mount points) end with a NUL.
std::string bytes_text(const std::vector<std::uint8_t>& bytes) {
    std::string text(bytes.begin(), bytes.end());
    while (!text.empty() && text.back() == '\0') {
        text.pop_back();
    }
    return text;
}

UdisksObject object_from(const sdbus::ObjectPath& path, const Interfaces& interfaces) {
    UdisksObject object;
    object.path = path;
    if (const auto block = interfaces.find(std::string{kBlock}); block != interfaces.end()) {
        const Properties& p = block->second;
        object.block = true;
        object.device = bytes_text(property<std::vector<std::uint8_t>>(p, "Device"));
        object.size = property<std::uint64_t>(p, "Size");
        object.id_usage = property<std::string>(p, "IdUsage");
        object.id_label = property<std::string>(p, "IdLabel");
        object.id_uuid = property<std::string>(p, "IdUUID");
        object.hint_ignore = property<bool>(p, "HintIgnore");
        object.hint_system = property<bool>(p, "HintSystem");
        object.drive = property<sdbus::ObjectPath>(p, "Drive", sdbus::ObjectPath{"/"});
        object.read_only = property<bool>(p, "ReadOnly");
    }
    if (const auto fs = interfaces.find(std::string{kFilesystem}); fs != interfaces.end()) {
        object.filesystem = true;
        for (const auto& point :
             property<std::vector<std::vector<std::uint8_t>>>(fs->second, "MountPoints")) {
            object.mount_points.emplace_back(bytes_text(point));
        }
    }
    if (const auto drive = interfaces.find(std::string{kDrive}); drive != interfaces.end()) {
        const Properties& p = drive->second;
        object.drive_interface = true;
        object.removable = property<bool>(p, "Removable");
        object.ejectable = property<bool>(p, "Ejectable");
        object.can_power_off = property<bool>(p, "CanPowerOff");
        object.connection_bus = property<std::string>(p, "ConnectionBus");
    }
    if (const auto loop = interfaces.find(std::string{kLoop}); loop != interfaces.end()) {
        object.loop = true;
        object.backing_file =
            bytes_text(property<std::vector<std::uint8_t>>(loop->second, "BackingFile"));
    }
    return object;
}

// The loop device has no Filesystem yet (udisks2 still probing it), or never will.
bool no_filesystem(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.UnknownMethod" ||
           name == "org.freedesktop.DBus.Error.UnknownInterface" ||
           name == "org.freedesktop.DBus.Error.UnknownObject";
}

// udisks2's errors as a person reads them.
std::string readable(const sdbus::Error& error) {
    const std::string& name = error.getName();
    if (name.ends_with(".DeviceBusy")) {
        return core::translatable("in use");
    }
    if (name.ends_with(".NotAuthorized") || name.ends_with(".NotAuthorizedCanObtain") ||
        name.ends_with(".NotAuthorizedDismissed")) {
        return core::tr("not allowed");
    }
    std::string message = error.getMessage();
    // "Error mounting /dev/sdb1 at /run/media/me/x: wrong fs type..." -> after the last ": ".
    if (const std::size_t colon = message.rfind(": "); colon != std::string::npos) {
        message = message.substr(colon + 2);
    }
    return message.empty() ? name : message;
}

}  // namespace

struct Udisks::Impl {
    core::EventLoop& loop;
    std::function<void()> changed;
    std::unique_ptr<sdbus::IConnection> connection;
    std::unique_ptr<sdbus::IProxy> manager;
    std::map<std::string, std::unique_ptr<sdbus::IProxy>> proxies;  // by object path
    sdbus::Slot signals;
    std::vector<UdisksObject> objects;
    std::vector<Volume> volumes;

    std::unique_ptr<BusLoop> bus;
    core::EventLoop::SourceId settle{0};
    std::set<core::EventLoop::SourceId> probes;  // loop devices waiting for their file system

    Impl(core::EventLoop& event_loop, std::function<void()> on_change)
        : loop{event_loop}, changed{std::move(on_change)} {}

    ~Impl() {
        loop.remove(settle);
        for (const core::EventLoop::SourceId probe : probes) {
            loop.remove(probe);
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    sdbus::IProxy& proxy(const std::string& path) {
        auto& slot = proxies[path];
        if (!slot) {
            slot = sdbus::createProxy(*connection, sdbus::ServiceName{std::string{kService}},
                                      sdbus::ObjectPath{path});
        }
        return *slot;
    }

    void pump() const {
        if (bus) {
            bus->pump();
        }
    }

    void read_objects() {
        if (bus->lost()) {
            return;  // a read asked for just before the bus went away
        }
        manager->callMethodAsync("GetManagedObjects")
            .onInterface("org.freedesktop.DBus.ObjectManager")
            .uponReplyInvoke([this](std::optional<sdbus::Error> error, const ManagedObjects& all) {
                if (error) {
                    log::warn("udisks: {}", error->getMessage());
                    return;
                }
                objects.clear();
                for (const auto& [path, interfaces] : all) {
                    objects.push_back(object_from(path, interfaces));
                }
                std::vector<Volume> fresh = volumes_from(objects);
                const auto same = [](const Volume& a, const Volume& b) {
                    return a.object == b.object && a.name == b.name &&
                           a.mount_point == b.mount_point && a.external == b.external;
                };
                if (!std::ranges::equal(fresh, volumes, same)) {
                    volumes = std::move(fresh);
                    if (changed) {
                        changed();
                    }
                }
            });
        pump();
    }

    void read_objects_soon() {
        if (settle != 0) {
            return;
        }
        settle = loop.add_timer(kSettle, std::chrono::milliseconds{0}, [this] {
            settle = 0;
            read_objects();
        });
    }

    // Lets a loop device go; it may be gone already (autoclear took it with the mount).
    void delete_loop(const std::string& path, std::function<void()> then) {
        proxy(path)
            .callMethodAsync("Delete")
            .onInterface(std::string{kLoop})
            .withArguments(std::map<std::string, sdbus::Variant>{})
            .uponReplyInvoke([path, then = std::move(then)](std::optional<sdbus::Error> error) {
                if (error && !no_filesystem(*error)) {
                    log::debug("udisks: {} not deleted: {}", path, error->getMessage());
                }
                then();
            });
        pump();
    }

    // Mounts the new loop device at path, waiting for udisks2 to find its file system; on any
    // failure the loop goes. Mounted, it is set to go away by itself when unmounted.
    void mount_loop(
        const std::string& path, int tries,
        std::function<void(const std::filesystem::path& where, const std::string& error)> done) {
        proxy(path)
            .callMethodAsync("Mount")
            .onInterface(std::string{kFilesystem})
            .withArguments(std::map<std::string, sdbus::Variant>{})
            .uponReplyInvoke([this, path, tries, done = std::move(done)](
                                 std::optional<sdbus::Error> error, const std::string& where) {
                if (!error) {
                    proxy(path)
                        .callMethodAsync("SetAutoclear")
                        .onInterface(std::string{kLoop})
                        .withArguments(true, std::map<std::string, sdbus::Variant>{})
                        .uponReplyInvoke([path](std::optional<sdbus::Error> failed) {
                            if (failed) {
                                log::debug("udisks: no autoclear on {}: {}", path,
                                           failed->getMessage());
                            }
                        });
                    pump();
                    done(where, {});
                    return;
                }
                if (no_filesystem(*error) && tries > 1) {
                    auto id = std::make_shared<core::EventLoop::SourceId>(0);
                    *id = loop.add_timer(kProbeWait, std::chrono::milliseconds{0},
                                         [this, path, tries, done, id] {
                                             probes.erase(*id);
                                             mount_loop(path, tries - 1, done);
                                         });
                    probes.insert(*id);
                    return;
                }
                const std::string why =
                    no_filesystem(*error) ? std::string{core::tr("no file system Nordend can open")}
                                          : readable(*error);
                delete_loop(path, [done, why] { done({}, why); });
            });
        pump();
    }

    [[nodiscard]] const UdisksObject* object(const std::string& path) const {
        const auto it = std::ranges::find(objects, path, &UdisksObject::path);
        return it == objects.end() ? nullptr : &*it;
    }
};

Udisks::Udisks(core::EventLoop& loop, std::function<void()> changed)
    : impl_{std::make_unique<Impl>(loop, std::move(changed))} {
    try {
        impl_->connection = sdbus::createSystemBusConnection();
        impl_->bus = std::make_unique<BusLoop>(loop, *impl_->connection, "udisks");
        impl_->manager =
            sdbus::createProxy(*impl_->connection, sdbus::ServiceName{std::string{kService}},
                               sdbus::ObjectPath{std::string{kManagerPath}});
        // Disks plugged in, unplugged, mounted, unmounted: whatever udisks2 says, read again.
        impl_->signals = impl_->connection->addMatch(
            "type='signal',sender='org.freedesktop.UDisks2'",
            [this](const sdbus::Message& /*message*/) { impl_->read_objects_soon(); },
            sdbus::return_slot);
        impl_->read_objects();
    } catch (const sdbus::Error& error) {
        log::warn("udisks: no system bus or udisks2 ({}): disks are not mounted from Nordend",
                  error.getMessage());
        impl_->manager.reset();
        impl_->bus.reset();
        impl_->connection.reset();
    }
}

Udisks::~Udisks() = default;

bool Udisks::available() const noexcept {
    return impl_->connection != nullptr && !impl_->bus->lost();
}

const std::vector<Volume>& Udisks::volumes() const noexcept { return impl_->volumes; }

void Udisks::mount(
    const std::string& volume,
    std::function<void(const std::filesystem::path& where, const std::string& error)> done) {
    if (!available()) {
        done({}, core::tr("udisks2 is not running"));
        return;
    }
    impl_->proxy(volume)
        .callMethodAsync("Mount")
        .onInterface(std::string{kFilesystem})
        .withArguments(std::map<std::string, sdbus::Variant>{})
        .uponReplyInvoke(
            [done = std::move(done)](std::optional<sdbus::Error> error, const std::string& where) {
                if (error) {
                    done({}, readable(*error));
                } else {
                    done(where, {});
                }
            });
    impl_->pump();
}

void Udisks::unmount(const std::string& volume, Done done) {
    if (!available()) {
        done(core::tr("udisks2 is not running"));
        return;
    }
    impl_->proxy(volume)
        .callMethodAsync("Unmount")
        .onInterface(std::string{kFilesystem})
        .withArguments(std::map<std::string, sdbus::Variant>{})
        .uponReplyInvoke([done = std::move(done)](std::optional<sdbus::Error> error) {
            done(error ? readable(*error) : std::string{});
        });
    impl_->pump();
}

void Udisks::mount_image(
    const std::filesystem::path& file,
    std::function<void(const std::filesystem::path& where, const std::string& error)> done) {
    if (!available()) {
        done({}, core::tr("udisks2 is not running"));
        return;
    }
    std::error_code error;
    const std::filesystem::path real = std::filesystem::canonical(file, error);
    if (error) {
        done({}, error.message());
        return;
    }
    const auto known = std::ranges::find(impl_->volumes, real, &Volume::image);
    if (known != impl_->volumes.end()) {
        if (known->mount_point) {
            done(*known->mount_point, {});
        } else {
            mount(known->object, std::move(done));
        }
        return;
    }
    // Opened here, read-only: udisks2 gets the file itself, never a path to open as root.
    const int fd = ::open(real.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        done({}, std::strerror(errno));
        return;
    }
    sdbus::UnixFd image{fd, sdbus::adopt_fd};
    impl_->proxy(std::string{kManagerObject})
        .callMethodAsync("LoopSetup")
        .onInterface(std::string{kManager})
        .withArguments(image,
                       std::map<std::string, sdbus::Variant>{
                           {"read-only", sdbus::Variant{true}},
                           {"no-part-scan", sdbus::Variant{true}},
                       })
        .uponReplyInvoke([this, done = std::move(done)](std::optional<sdbus::Error> failed,
                                                        const sdbus::ObjectPath& loop) {
            if (failed) {
                done({}, readable(*failed));
                return;
            }
            impl_->mount_loop(loop, kProbeTries, done);
        });
    impl_->pump();
}

void Udisks::eject(const std::string& volume, Done done) {
    if (!available()) {
        done(core::tr("udisks2 is not running"));
        return;
    }
    const auto it = std::ranges::find(impl_->volumes, volume, &Volume::object);
    if (it == impl_->volumes.end()) {
        done(core::tr("it is gone already"));
        return;
    }
    if (!it->image.empty()) {  // a disc image: unmounted, then its loop device let go
        const auto let_go = [this, volume, done] {
            impl_->delete_loop(volume, [done] { done({}); });
        };
        if (!it->mount_point) {
            let_go();
            return;
        }
        unmount(volume, [let_go, done](const std::string& error) {
            if (!error.empty()) {
                done(error);
                return;
            }
            let_go();
        });
        return;
    }
    std::vector<std::string> mounted;
    for (const Volume* other : on_same_drive(impl_->volumes, volume)) {
        mounted.push_back(other->object);
    }
    const std::string drive = it->drive;
    // One after the other, then the drive; the first error stops it.
    auto next = std::make_shared<std::function<void(std::size_t)>>();
    *next = [this, mounted, drive, done = std::move(done), next](std::size_t index) {
        if (index < mounted.size()) {
            unmount(mounted[index], [done, next, index](const std::string& error) {
                if (!error.empty()) {
                    done(error);
                    *next = nullptr;  // the cycle through the lambda ends here
                    return;
                }
                (*next)(index + 1);
            });
            return;
        }
        const UdisksObject* const object = impl_->object(drive);
        if (drive == "/" || object == nullptr) {
            done({});  // nothing to power off: unmounted is all
            *next = nullptr;
            return;
        }
        const bool power_off = object->can_power_off;
        impl_->proxy(drive)
            .callMethodAsync(power_off ? "PowerOff" : "Eject")
            .onInterface(std::string{kDrive})
            .withArguments(std::map<std::string, sdbus::Variant>{})
            .uponReplyInvoke([done](std::optional<sdbus::Error> error) {
                if (!error) {
                    done({});
                } else if (error->getName().ends_with(".DeviceBusy")) {
                    // PowerOff answers DeviceBusy while anything else on the drive is mounted or
                    // unlocked (a file system not listed, a LUKS container, a drive of the same
                    // device). Pass its reason on: "in use" would mean files left open.
                    done(power_off_refusal(error->getMessage()));
                } else {
                    done(readable(*error));
                }
            });
        impl_->pump();
        *next = nullptr;
    };
    (*next)(0);
}

}  // namespace nordend::platform
