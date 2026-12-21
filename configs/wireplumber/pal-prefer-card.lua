-- WirePlumber policy script: the PAL card and the ALSA card of the SoC are
-- alternatives, and PAL is used when it is there.
--
-- PAL and the ALSA card open the same backend PCM devices, and ALSA offers
-- no usable endpoint on a board that runs AudioReach (no front-end PCM, no
-- UCM profile).  Neither is required: PipeWire loads the PAL module with
-- "nofail", and this script decides what WirePlumber does with the other
-- one.
--
--   PAL card present   The ALSA card of the SoC is switched off (profile
--                      "off").  The card stays visible with pw-cli and the
--                      profile can still be changed by hand.
--
--   PAL card missing   The ALSA card is left alone, and the setting
--                      node.features.audio.no-dsp that 51-pal-no-dsp.conf
--                      turns on is turned off again.  No-dsp runs the
--                      adapter of every node in passthrough; the ALSA sink
--                      of an AudioReach board then never gets activated and
--                      WirePlumber sets no default sink or source.
--
-- Only ALSA cards on the platform bus are touched (device.name starts with
-- alsa_card.platform-); USB, PCI and Bluetooth devices are not.
--
-- The PAL card is looked up once, when WirePlumber has read the registry.
-- A device that appears before that is switched off afterwards, so the
-- order of the two does not matter.  The setting is changed at run time
-- only; nothing is saved.

cutils = require ("common-utils")
log = Log.open_topic ("s-device")

local NO_DSP = "node.features.audio.no-dsp"

-- nil until the registry has been read, then true or false
local pal_present = nil
local settings_ready = false

local pal_om = ObjectManager {
  Interest {
    type = "device",
    Constraint { "device.api", "=", "pal" },
  }
}

local settings_om = ObjectManager {
  Interest {
    type = "metadata",
    Constraint { "metadata.name", "=", "sm-settings" },
  }
}

local function isSocAlsaCard (device)
  local props = device.properties
  return props ["device.api"] == "alsa" and
      (props ["device.name"] or ""):find ("^alsa_card%.platform%-") ~= nil
end

local function findOffProfile (device)
  for p in device:iterate_params ("EnumProfile") do
    local profile = cutils.parseParam (p, "EnumProfile")
    if profile and profile.name == "off" then
      return profile
    end
  end
  return nil
end

-- run once both lookups are complete
local function update ()
  if pal_present == nil or not settings_ready then
    return
  end

  if pal_present then
    -- ALSA cards that were created before the PAL card was known
    local source = Plugin.find ("standard-event-source")
    local device_om = source:call ("get-object-manager", "device")
    for device in device_om:iterate () do
      if isSocAlsaCard (device) then
        source:call ("push-event", "select-profile", device, nil)
      end
    end
  elseif Settings.get_boolean (NO_DSP) then
    local metadata = settings_om:lookup ()
    if metadata ~= nil then
      log:info ("no PAL card: " .. NO_DSP .. " = false")
      metadata:set (0, NO_DSP, "Spa:String:JSON", "false")
    end
  end
end

pal_om:connect ("installed", function ()
  pal_present = pal_om:lookup () ~= nil
  update ()
end)

settings_om:connect ("installed", function ()
  settings_ready = true
  update ()
end)

pal_om:activate ()
settings_om:activate ()

SimpleEventHook {
  name = "device/pal-prefer-card",
  -- first of the select-profile chain, so the stored profile does not bring
  -- the card back
  before = { "device/find-calling-profile", "device/find-stored-profile" },
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-profile" },
      Constraint { "device.api", "=", "alsa" },
      Constraint { "device.name", "matches", "alsa_card.platform-*" },
    },
  },
  execute = function (event)
    if not pal_present then
      return
    end

    local device = event:get_subject ()
    local off = findOffProfile (device)
    if off == nil then
      return
    end

    log:info (device, "PAL card present, switching off " ..
        (device.properties ["device.name"] or "the ALSA card"))
    event:set_data ("selected-profile", off)
  end
}:register ()
