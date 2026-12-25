// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The place of the computer on Windows (WEBKIT_WITH_GEOLOCATION): the Geolocator of the Windows Runtime. The user can
// turn it off for all programs in the settings of Windows: then there is no place.

#include "platform/windows/win.hpp"

#include <windows.devices.geolocation.h>
#include <windows.foundation.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <chrono>
#include <cmath>

namespace webkit::platform::win {

namespace {

namespace geo = ABI::Windows::Devices::Geolocation;
namespace wf = ABI::Windows::Foundation;
using Microsoft::WRL::Callback;
using Microsoft::WRL::FtmBase;
using Microsoft::WRL::Implements;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

template <class Interface, class F>
ComPtr<Interface> agile(F&& f)
{
    // (The runtime calls it on its own threads.)
    return Callback<Implements<RuntimeClassFlags<ClassicCom>, Interface, FtmBase>>(std::forward<F>(f));
}

double valueOf(wf::IReference<double>* r)
{
    double v = NAN;
    if (r)
        r->get_Value(&v);
    return v;
}

bool positionOf(geo::IGeoposition* position, GeoPosition& out)
{
    ComPtr<geo::IGeocoordinate> c;
    if (!position || FAILED(position->get_Coordinate(c.GetAddressOf())) || !c)
        return false;
    ComPtr<geo::IGeocoordinateWithPoint> withPoint;
    ComPtr<geo::IGeopoint> point;
    geo::BasicGeoposition place{};
    if (FAILED(c.As(&withPoint)) || FAILED(withPoint->get_Point(point.GetAddressOf())) || !point || FAILED(point->get_Position(&place)))
        return false;
    out.latitude = place.Latitude;
    out.longitude = place.Longitude;
    c->get_Accuracy(&out.accuracy);
    ComPtr<wf::IReference<double>> r;
    if (SUCCEEDED(c->get_AltitudeAccuracy(r.ReleaseAndGetAddressOf())) && r) {
        out.altitudeAccuracy = valueOf(r.Get());
        out.altitude = place.Altitude;
    }
    if (SUCCEEDED(c->get_Heading(r.ReleaseAndGetAddressOf())))
        out.heading = valueOf(r.Get());
    if (SUCCEEDED(c->get_Speed(r.ReleaseAndGetAddressOf())))
        out.speed = valueOf(r.Get());
    out.time = double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    return true;
}

class WinLocation final : public Location
{
public:
    static std::unique_ptr<WinLocation> open(bool precise, LocationSink sink)
    {
        auto out = std::make_unique<WinLocation>();
        ComPtr<IInspectable> made;
        if (FAILED(RoActivateInstance(Microsoft::WRL::Wrappers::HStringReference(RuntimeClass_Windows_Devices_Geolocation_Geolocator).Get(), made.GetAddressOf())) ||
            FAILED(made.As(&out->locator_)))
            return nullptr;
        geo::IGeolocator* locator = out->locator_.Get();
        locator->put_DesiredAccuracy(precise ? geo::PositionAccuracy_High : geo::PositionAccuracy_Default);
        locator->put_ReportInterval(1000);
        using Moved = wf::ITypedEventHandler<geo::Geolocator*, geo::PositionChangedEventArgs*>;
        using Status = wf::ITypedEventHandler<geo::Geolocator*, geo::StatusChangedEventArgs*>;
        const auto moved = agile<Moved>([sink](geo::IGeolocator*, geo::IPositionChangedEventArgs* args) {
            ComPtr<geo::IGeoposition> position;
            GeoPosition p;
            if (args && SUCCEEDED(args->get_Position(position.GetAddressOf())) && positionOf(position.Get(), p))
                sink(&p);
            return S_OK;
        });
        const auto status = agile<Status>([sink](geo::IGeolocator*, geo::IStatusChangedEventArgs* args) {
            geo::PositionStatus s = geo::PositionStatus_Ready;
            if (args && SUCCEEDED(args->get_Status(&s)) && (s == geo::PositionStatus_Disabled || s == geo::PositionStatus_NotAvailable))
                sink(nullptr);
            return S_OK;
        });
        // (The first handler of the positions starts the locator.)
        if (!moved || !status || FAILED(locator->add_StatusChanged(status.Get(), &out->status_)) || FAILED(locator->add_PositionChanged(moved.Get(), &out->moved_)))
            return nullptr;
        return out;
    }
    ~WinLocation() override
    {
        if (locator_) {
            locator_->remove_PositionChanged(moved_);
            locator_->remove_StatusChanged(status_);
        }
    }

private:
    ComPtr<geo::IGeolocator> locator_;
    EventRegistrationToken moved_{}, status_{};
};

}  // namespace

std::unique_ptr<Location> openLocation(bool precise, LocationSink sink) { return WinLocation::open(precise, std::move(sink)); }

}  // namespace webkit::platform::win
