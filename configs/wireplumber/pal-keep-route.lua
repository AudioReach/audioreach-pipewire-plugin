-- WirePlumber policy hook for the AudioReach PAL card (opt-in).
--
-- Stock WirePlumber (device/select-routes.lua) reacts to a change in the
-- availability of *any* route of the card by choosing a new best route for
-- *every* device of the card and ignoring the routes that are active.  On
-- an ALSA card that is rarely noticed.  On the PAL card it means that
-- plugging the headset microphone moves a sink the user had explicitly put
-- on "speaker" back to "headphones", although nothing about that sink
-- changed.
--
-- This hook runs after device/find-best-routes and puts the current route
-- back for every device for which
--
--   * the current route is still available, and
--   * none of the routes that can serve that device changed availability.
--
-- Everything else keeps the stock behaviour: a route that just became
-- available is selected (plug headphones: playback moves to them), and a
-- device whose route went away gets the best remaining one.
--
-- Only cards with device.api = "pal" are touched, and only when the profile
-- did not change (at startup the stored routes are restored by the stock
-- hooks).  The hook needs no new state: it reads the Route param the card
-- already publishes and the route cache WirePlumber already keeps.
--
-- Tested with WirePlumber 0.5.21; the hook points, the cache fields and
-- the event data it relies on are the same in 0.5.8 and 0.5.14.

cutils = require ("common-utils")
devinfo = require ("device-info-cache")
log = Log.open_topic ("s-device")

SimpleEventHook {
  name = "device/pal-keep-current-route",
  after = "device/find-best-routes",
  before = { "device/apply-route-props", "device/apply-routes" },
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-routes" },
      Constraint { "profile.changed", "=", "false" },
      Constraint { "profile.active-device-ids", "is-present" },
    },
  },
  execute = function (event)
    local device = event:get_subject ()
    if device.properties ["device.api"] ~= "pal" then
      return
    end

    -- find-best-routes always sets this, even when it selected nothing
    local selected_routes = event:get_data ("selected-routes")
    if not selected_routes then
      return
    end

    local dev_info = devinfo:get_device_info (device)
    if not dev_info then
      return
    end

    -- the route each device id is on right now
    local current = {}
    for p in device:iterate_params ("Route") do
      local r = cutils.parseParam (p, "Route")
      if r and r.device ~= nil and r.index ~= nil then
        current [r.device] = r.index
      end
    end

    local active_ids = event:get_properties () ["profile.active-device-ids"]
    active_ids = Json.Raw (active_ids):parse ()

    for _, device_id in ipairs (active_ids) do
      local index = current [device_id]
      local cur_ri = index and dev_info.route_infos [index]

      -- nothing to keep, or the route is gone: leave it to the stock choice
      if not cur_ri or cur_ri.available == "no" then
        goto next_device_id
      end

      -- did anything that can serve this device change availability?
      for _, ri in pairs (dev_info.route_infos) do
        if cutils.arrayContains (ri.devices, device_id) and
              (ri.profiles == nil or
               cutils.arrayContains (ri.profiles, dev_info.active_profile)) and
              ri.available ~= ri.prev_available then
          goto next_device_id
        end
      end

      local keep = Json.Object { index = index }:to_string ()
      if selected_routes [tostring (device_id)] ~= keep then
        log:info (device, string.format (
            "keeping route '%s' on device ID %s", cur_ri.name, tostring (device_id)))
        selected_routes [tostring (device_id)] = keep
      end

      ::next_device_id::
    end

    event:set_data ("selected-routes", selected_routes)
  end
}:register ()
