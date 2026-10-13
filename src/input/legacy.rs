use super::{Input, PoseData, WriteOnDrop};
use crate::{
    input::{ManifestLoadedActions, profiles::{self, RunWithProfile}},
    openxr_data::{self},
};
use log::{debug, info, trace, warn};
use openvr as vr;
use openxr as xr;
use std::collections::HashSet;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::time::Instant;

#[derive(Default)]
pub(super) struct LegacyState {
    packet_num: AtomicU32,
    got_state_this_frame: [AtomicBool; 2],
    // Derived, once-per-frame state for the Menu/Home short-press pass-through (see
    // check_system_recenter_hold and get_legacy_controller_state's System-button block).
    // `menu_passthrough_pressed` is recomputed every frame by check_system_recenter_hold;
    // `menu_passthrough_reported` is the value last actually surfaced to a game, used purely
    // to detect the press/release transition for event generation (it persists across
    // frames, unlike `got_state_this_frame`, which resets every frame).
    menu_passthrough_pressed: [AtomicBool; 2],
    menu_passthrough_reported: [AtomicBool; 2],
}

impl LegacyState {
    pub fn on_action_sync(&self) {
        self.packet_num.fetch_add(1, Ordering::Relaxed);
        for state in &self.got_state_this_frame {
            state.store(false, Ordering::Relaxed);
        }
    }
}

// Adapted from openvr.h
pub const fn button_mask_from_id(id: vr::EVRButtonId) -> u64 {
    1_u64 << (id as u32)
}
#[macro_export]
macro_rules! button_mask_from_ids {
    ($($x:expr), * $(,)?) => {
        0u64 $(| button_mask_from_id($x))*
    };
}

impl<C: openxr_data::Compositor> Input<C> {
    /// Returns this session's legacy action data, creating it if it doesn't exist yet. Does
    /// NOT suggest interaction profile bindings, attach, or sync it -- see
    /// `suggest_legacy_bindings_except` below for suggesting bindings; the caller is
    /// responsible for including `.set` in its own `attach_action_sets`/`sync_actions` calls,
    /// since `xrAttachSessionActionSets` is call-once per session and callers of this function
    /// (`setup_legacy_actions` below, and `action_manifest::load_action_manifest`) each need
    /// to fold it into whichever single attach call they're the one making.
    ///
    /// This is the fix for legacy `GetControllerState` going permanently dead once a game
    /// loaded an action manifest: previously the legacy action set was ONLY ever created here,
    /// exclusively from setup_legacy_actions, which frame_start_update only called when NO
    /// manifest was loaded. Now load_action_manifest calls this too, so the legacy set exists
    /// and is attached+synced (see frame_start_update and get_legacy_controller_state)
    /// regardless of whether a manifest is also loaded.
    ///
    /// Split from suggesting interaction-profile bindings (unlike the single get-or-suggest
    /// function this used to be) so `load_action_manifest` can create this data BEFORE
    /// suggesting bindings for the manifest's own profiles, then fold that SAME profile's
    /// legacy bindings into ONE suggest call instead of a second, separate one -- see
    /// `legacy_bindings_for_profile` and `suggest_legacy_bindings_except` below, and
    /// `action_manifest::load_bindings_for_profile`. `xrSuggestInteractionProfileBindings`
    /// REPLACES the runtime's stored bindings for a given interaction profile rather than
    /// merging with an earlier call for that same profile, so two calls for the same profile
    /// clobber instead of accumulating -- this was the root cause of xrizer patch 0004's
    /// manifest-actions-dead-on-arrival regression (see docs/89 in the reverb-g2 project): the
    /// legacy-only suggest that used to happen unconditionally here, for every profile,
    /// always ran AFTER the manifest's own suggest, silently discarding it.
    pub(super) fn get_or_create_legacy_action_data<'a>(
        &self,
        input_data: &'a super::InputSessionData,
    ) -> &'a LegacyActionData {
        input_data.legacy_actions.get_or_init(|| {
            // LegacyActionData::new logs "creating legacy actions" itself.
            LegacyActionData::new(
                &self.openxr.instance,
                self.subaction_paths.left,
                self.subaction_paths.right,
            )
        })
    }

    /// Returns this profile's legacy bindings (menu/trigger/squeeze/xy/the dedicated
    /// recenter-hold action/etc, plus the grip pose and haptic bindings), for the caller to
    /// fold into a single `suggest_interaction_profile_bindings` call alongside any manifest
    /// bindings for the SAME profile -- see `action_manifest::load_bindings_for_profile`. Does
    /// NOT suggest anything itself.
    pub(super) fn legacy_bindings_for_profile<'a, P: super::InteractionProfile>(
        &self,
        legacy: &'a LegacyActionData,
        pose_data: &'a PoseData,
    ) -> Vec<xr::Binding<'a>> {
        let conv = super::profiles::InputToXrPath::new(&self.openxr.instance);
        P::legacy_bindings(&conv)
            .into_iter(&legacy.actions, pose_data)
            .collect()
    }

    /// Suggests this session's legacy-only bindings for every interaction profile xrizer
    /// supports, EXCEPT the profiles named in `already_bound`. Use this for whichever
    /// profiles the caller has NOT already suggested bindings for via some other, merged call
    /// (see `legacy_bindings_for_profile` above) -- e.g. `load_action_manifest` passes the set
    /// of profiles its own manifest just suggested bindings for, so a Vive/Knuckles/etc. wand
    /// connected alongside a Touch-only manifest still gets working legacy
    /// `GetControllerState`, while Touch itself is skipped here because its legacy bindings
    /// were already folded into the manifest's own suggest call for it.
    /// `setup_legacy_actions` (the no-manifest-ever path) passes an empty set, suggesting
    /// legacy bindings for every supported profile, same as before this function was split
    /// out of the old `get_or_create_legacy_actions`.
    ///
    /// Calling this for a profile in `already_bound` would silently REPLACE (not merge with)
    /// that earlier suggest call -- see `get_or_create_legacy_action_data`'s doc comment.
    pub(super) fn suggest_legacy_bindings_except(
        &self,
        legacy: &LegacyActionData,
        pose_data: &PoseData,
        already_bound: &HashSet<&'static str>,
    ) {
        profiles::run_for_all_profiles(&mut Runner {
            openxr: &self.openxr,
            pose_data,
            legacy,
            already_bound,
        });

        struct Runner<'a, C: openxr_data::Compositor> {
            openxr: &'a super::OpenXrData<C>,
            pose_data: &'a PoseData,
            legacy: &'a LegacyActionData,
            already_bound: &'a HashSet<&'static str>,
        }

        impl<C: openxr_data::Compositor> RunWithProfile for Runner<'_, C> {
            fn run<P: super::InteractionProfile>(&mut self) {
                if !P::has_required_extensions(&self.openxr.enabled_extensions) {
                    return;
                }
                if self.already_bound.contains(P::profile_path()) {
                    debug!(
                        "skipping legacy-only suggest for {} -- already suggested alongside manifest bindings",
                        P::profile_path()
                    );
                    return;
                }

                let conv = super::profiles::InputToXrPath::new(&self.openxr.instance);
                let bindings = P::legacy_bindings(&conv);
                self.openxr
                    .instance
                    .suggest_interaction_profile_bindings(
                        self.openxr
                            .instance
                            .string_to_path(P::profile_path())
                            .unwrap(),
                        &bindings
                            .into_iter(&self.legacy.actions, self.pose_data)
                            .collect::<Vec<_>>(),
                    )
                    .unwrap();
            }
        }
    }

    /// Sets up legacy actions as the ONLY thing attached to the session (the no-manifest-ever
    /// path -- see frame_start_update's `None` branch). Titles that later load a manifest via
    /// SetActionManifestPath force a session restart specifically because this already did a
    /// call-once `attach_action_sets`; the restarted session's legacy set is then created fresh
    /// (via get_or_create_legacy_action_data above) as part of THAT attach call instead, so it
    /// isn't dropped.
    pub fn setup_legacy_actions(&self) {
        let session_data = self.openxr.session_data.get();
        let session = &session_data.session;
        let input_data = &session_data.input_data;

        let legacy = self.get_or_create_legacy_action_data(input_data);
        let pose_data = input_data.pose_data.get().unwrap();
        // No manifest exists on this path, so there's nothing to skip -- suggest legacy
        // bindings for every supported profile, same as get_or_create_legacy_actions used to
        // do in one shot before it was split.
        self.suggest_legacy_bindings_except(legacy, pose_data, &HashSet::new());
        let pose_set = &pose_data.set;

        session
            .attach_action_sets(&[&legacy.set, pose_set])
            .unwrap();
        session
            .sync_actions(&[
                xr::ActiveActionSet::new(&legacy.set),
                xr::ActiveActionSet::new(pose_set),
            ])
            .unwrap();
    }

    pub fn legacy_haptic(
        &self,
        device_index: vr::TrackedDeviceIndex_t,
        _axis_id: u32, // TODO: what is this for?
        duration_us: std::ffi::c_ushort,
    ) {
        let Some(hand) = self.device_index_to_hand(device_index) else {
            debug!("tried triggering haptic on invalid device index: {device_index}");
            return;
        };
        let hand_path = self.get_subaction_path(hand);

        let data = self.openxr.session_data.get();
        if let Some(manifest_actions) = data.input_data.get_loaded_actions() {
            // Game provided action manifest but also calls the legacy action's pulse method.
            self.legacy_haptic_via_manifest(manifest_actions, hand_path, duration_us);
            return;
        }

        let Some(legacy) = data.input_data.get_legacy_actions() else {
            debug!("tried triggering haptic, but legacy actions aren't ready");
            return;
        };

        let duration_nanos = std::time::Duration::from_micros(duration_us as u64).as_nanos();

        debug!(
            "triggering legacy haptic for {duration_us} microseconds ({} seconds/{} milliseconds)",
            std::time::Duration::from_micros(duration_us as _).as_secs_f32(),
            std::time::Duration::from_micros(duration_us as _).as_millis()
        );

        if let Err(e) = legacy.actions.haptic.apply_feedback(
            &data.session,
            hand_path,
            &xr::HapticVibration::new()
                .amplitude(1.0)
                .frequency(xr::FREQUENCY_UNSPECIFIED)
                .duration(xr::Duration::from_nanos(duration_nanos as i64)),
        ) {
            warn!("Failed to trigger haptic: {e:?}");
        }
    }

    /// Trigger a full amplitude vibration on the given path via the global `haptic_action` in our
    /// loaded Manifest Actions.
    ///
    /// This is necessary for the legacy input system to handle because applications may call
    /// legacy-input haptic interface functions while providing manifest files.
    fn legacy_haptic_via_manifest(
        &self,
        manifest_actions: &ManifestLoadedActions,
        hand_path: xr::Path,
        duration_us: ::std::ffi::c_ushort,
    ) {
        trace!("triggered legacy haptic while using action manifest");
        manifest_actions
            .haptic_action
            .apply_feedback(
                &self.openxr.session_data.get().session,
                hand_path,
                &xr::HapticVibration::new()
                    .amplitude(1.0)
                    .frequency(xr::FREQUENCY_UNSPECIFIED)
                    .duration(xr::Duration::from_nanos(i64::from(duration_us) * 1000)),
            )
            .unwrap();
    }

    pub fn get_legacy_controller_state(
        &self,
        device_index: vr::TrackedDeviceIndex_t,
        state: *mut vr::VRControllerState_t,
        state_size: u32,
    ) -> bool {
        if state_size as usize != std::mem::size_of::<vr::VRControllerState_t>() {
            warn!(
                "Got an unexpected size for VRControllerState_t (expected {}, got {state_size})",
                std::mem::size_of::<vr::VRControllerState_t>()
            );
            return false;
        }

        if state.is_null() {
            return false;
        }

        let mut state = WriteOnDrop::new(state);
        let state = &mut state.value;

        let data = self.openxr.session_data.get();
        // Note: this used to unconditionally return false once a manifest was loaded
        // (`data.input_data.get_loaded_actions().is_some()`). Legacy actions are now always
        // attached and synced alongside a manifest (see load_action_manifest and
        // frame_start_update), so the only real gate left is whether they're ready yet.
        let Some(legacy) = data.input_data.get_legacy_actions() else {
            debug!("tried getting controller state, but legacy actions aren't ready");
            return false;
        };
        let actions = &legacy.actions;

        let Some(hand) = self.device_index_to_hand(device_index) else {
            debug!(
                "tried getting controller state, but device index {device_index} is invalid or not a controller!"
            );
            return false;
        };

        let hand_path = self.get_subaction_path(hand);

        let data = self.openxr.session_data.get();

        state.unPacketNum = self.legacy_state.packet_num.load(Ordering::Relaxed);

        // Only send the input event if we haven't already.
        let mut events = self.legacy_state.got_state_this_frame[hand as usize - 1]
            .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
            .is_ok()
            .then(|| self.events.lock().unwrap());

        let mut read_button =
            |id, click_action: &xr::Action<bool>, touch_action: Option<&xr::Action<bool>>| {
                let touch_state = touch_action.map(|a| a.state(&data.session, hand_path).unwrap());
                let touched = touch_state.is_some_and(|s| s.current_state);
                state.ulButtonTouched |= button_mask_from_id(id) & (touched as u64 * u64::MAX);

                let click_state = click_action.state(&data.session, hand_path).unwrap();
                let pressed = click_state.current_state;
                state.ulButtonPressed |= button_mask_from_id(id) & (pressed as u64 * u64::MAX);

                if let Some(events) = &mut events {
                    if touch_state.is_some_and(|s| s.changed_since_last_sync) {
                        events.push_back(super::InputEvent {
                            ty: if touched {
                                vr::EVREventType::ButtonTouch
                            } else {
                                vr::EVREventType::ButtonUntouch
                            },
                            index: device_index,
                            data: vr::VREvent_Controller_t { button: id as u32 },
                        });
                    }
                    if click_state.changed_since_last_sync {
                        events.push_back(super::InputEvent {
                            ty: if pressed {
                                vr::EVREventType::ButtonPress
                            } else {
                                vr::EVREventType::ButtonUnpress
                            },
                            index: device_index,
                            data: vr::VREvent_Controller_t { button: id as u32 },
                        });
                    }
                }
            };

        read_button(
            vr::EVRButtonId::Axis0,
            &actions.main_xy_click,
            Some(&actions.main_xy_touch),
        );
        read_button(
            vr::EVRButtonId::SteamVR_Trigger,
            &actions.trigger_click,
            None,
        );
        read_button(vr::EVRButtonId::ApplicationMenu, &actions.app_menu, None);
        read_button(vr::EVRButtonId::A, &actions.a, None);
        read_button(vr::EVRButtonId::Grip, &actions.squeeze_click, None);
        read_button(vr::EVRButtonId::Axis2, &actions.squeeze_click, None);

        // Short-press pass-through of the physical Menu/Home button (see
        // check_system_recenter_hold, which recomputes menu_passthrough_pressed once per
        // frame). It can't reuse read_button above because its value is a derived/overridden
        // signal (real hardware state gets force-cleared the instant a hold completes and
        // recenter fires), not a raw OpenXR action's own changed_since_last_sync -- so
        // transitions are tracked by hand here via menu_passthrough_reported instead.
        //
        // Exposed via System: ApplicationMenu is already Y/B (app_menu, above) and A is
        // already X/A on this profile (see profiles::oculus_touch), so System is the one
        // legacy button slot with no other claim on it -- and every profile's
        // `legacy_buttons_mask` already advertises System as present, it was just never
        // actually populated (see profiles::ProfileProperties::legacy_buttons_mask).
        {
            let pressed = self.legacy_state.menu_passthrough_pressed[hand as usize - 1]
                .load(Ordering::Relaxed);
            state.ulButtonPressed |=
                button_mask_from_id(vr::EVRButtonId::System) & (pressed as u64 * u64::MAX);

            let prev = self.legacy_state.menu_passthrough_reported[hand as usize - 1]
                .swap(pressed, Ordering::Relaxed);
            if pressed != prev
                && let Some(events) = &mut events
            {
                events.push_back(super::InputEvent {
                    ty: if pressed {
                        vr::EVREventType::ButtonPress
                    } else {
                        vr::EVREventType::ButtonUnpress
                    },
                    index: device_index,
                    data: vr::VREvent_Controller_t {
                        button: vr::EVRButtonId::System as u32,
                    },
                });
            }
        }

        let j = actions.main_xy.state(&data.session, hand_path).unwrap();
        state.rAxis[0] = vr::VRControllerAxis_t {
            x: j.current_state.x,
            y: j.current_state.y,
        };

        let t = actions.trigger.state(&data.session, hand_path).unwrap();
        state.rAxis[1] = vr::VRControllerAxis_t {
            x: t.current_state,
            y: 0.0,
        };

        let s = actions.squeeze.state(&data.session, hand_path).unwrap();
        state.rAxis[2] = vr::VRControllerAxis_t {
            x: s.current_state,
            y: 0.0,
        };

        true
    }

    /// No dashboard/vrmonitor exists in this reimplementation, so there's normally no way
    /// to recenter a game that doesn't expose its own in-game recenter option -- SLAM
    /// origin drift just stays baked in for the whole session. Real SteamVR provides a
    /// global "hold the menu button" shortcut for this via its dashboard; this reproduces
    /// that using system_recenter, a dedicated action bound to the real physical menu
    /// button(s) where one exists (see each profile's `legacy_bindings`).
    ///
    /// The physical button is passed through to games as a short press/release (see
    /// get_legacy_controller_state's System-button block, fed by menu_passthrough_pressed
    /// below) and only suppressed once a hold actually completes and recenter fires -- so
    /// a game never sees the button "stuck" down for the rest of a multi-second hold, but
    /// does see the press start, the same way real SteamVR's own dashboard shortcut lets an
    /// app see a press begin before the compositor takes over. This is a deliberate change
    /// from the very first version of this feature, which reused the app_menu action
    /// directly instead of a dedicated one and broke in-game input on real hardware --
    /// games received real menu-press events for the entire recenter hold and got stuck in
    /// their own paused/menu state. That failure mode was about reusing the WRONG action
    /// (app_menu is already Y/B's ApplicationMenu semantic), not about exposing the
    /// physical button at all -- system_recenter has always been a separate, dedicated
    /// action, so passing ITS state through under a separate button ID (System, see
    /// get_legacy_controller_state) doesn't reintroduce that bug.
    ///
    /// Called once per frame from Input::frame_start_update, regardless of which game is
    /// running or whether it has a manifest loaded, so both the recenter shortcut and the
    /// pass-through work the same way in every mode.
    pub fn check_system_recenter_hold(&self) {
        let (held_left, held_right) = {
            let data = self.openxr.session_data.get();
            let Some(legacy) = data.input_data.get_legacy_actions() else {
                self.legacy_state.menu_passthrough_pressed[0].store(false, Ordering::Relaxed);
                self.legacy_state.menu_passthrough_pressed[1].store(false, Ordering::Relaxed);
                return;
            };
            let held = |hand: openxr_data::Hand| {
                let hand_path = self.get_subaction_path(hand);
                legacy
                    .actions
                    .system_recenter
                    .state(&data.session, hand_path)
                    .map(|s| s.current_state)
                    .unwrap_or(false)
            };
            (held(openxr_data::Hand::Left), held(openxr_data::Hand::Right))
        }; // session_data read guard dropped here -- reset_tracking_space below takes a write lock

        let held = held_left || held_right;

        let mut hold_since = self.system_recenter_hold.lock().unwrap();
        if held {
            let since = *hold_since.get_or_insert_with(Instant::now);
            if !self.system_recenter_fired.load(Ordering::Relaxed) && since.elapsed() >= recenter_hold_duration()
            {
                info!(
                    "menu button held {:?} -- recentering play space",
                    since.elapsed()
                );
                self.openxr
                    .reset_tracking_space(vr::ETrackingUniverseOrigin::Standing);
                self.system_recenter_fired.store(true, Ordering::Relaxed);
            }
        } else {
            *hold_since = None;
            self.system_recenter_fired.store(false, Ordering::Relaxed);
        }
        drop(hold_since);

        let fired = self.system_recenter_fired.load(Ordering::Relaxed);
        self.legacy_state.menu_passthrough_pressed[0].store(held_left && !fired, Ordering::Relaxed);
        self.legacy_state.menu_passthrough_pressed[1].store(held_right && !fired, Ordering::Relaxed);
    }
}

fn recenter_hold_duration() -> std::time::Duration {
    // Parsed once. Duration::from_secs_f32 panics on a negative, NaN, infinite or huge value,
    // and this runs every frame the menu button is held, so anything outside 0.1-60 s falls
    // back to the 3 s default instead of aborting the game.
    static HOLD: std::sync::OnceLock<std::time::Duration> = std::sync::OnceLock::new();
    *HOLD.get_or_init(|| {
        std::env::var("XRIZER_RECENTER_HOLD_SECS")
            .ok()
            .and_then(|s| s.trim().parse::<f32>().ok())
            .filter(|secs| secs.is_finite() && (0.1..=60.0).contains(secs))
            .and_then(|secs| std::time::Duration::try_from_secs_f32(secs).ok())
            .unwrap_or(std::time::Duration::from_secs(3))
    })
}

mod marker {
    use openxr as xr;
    // Some type magic to parameterize our legacy actions to act as actions or bindings
    pub trait ActionsMarker {
        type T<U: xr::ActionTy>;
    }
    pub struct Actions;
    pub struct Bindings {
        // This pose is handled separately, in the PoseData struct,
        // so we don't use an action for it, but we still need the binding.
        pub grip_pose: Vec<xr::Path>,
    }
    impl ActionsMarker for Actions {
        type T<U: xr::ActionTy> = xr::Action<U>;
    }
    impl ActionsMarker for Bindings {
        type T<U: xr::ActionTy> = Vec<xr::Path>;
    }

    pub type Action<T, M> = <M as ActionsMarker>::T<T>;
}
pub(super) use marker::Bindings;
use marker::*;

////////////////////////
// Whenever a field is added to this struct, it also needs to be added to LegacyBindings::into_iter below
///////////////////////
#[allow(private_interfaces, private_bounds)]
pub(super) struct Legacy<M: ActionsMarker> {
    pub app_menu: Action<bool, M>,
    // Separate from app_menu: bound ONLY to the real physical menu/system button where one
    // exists, never surfaced to games (see check_system_recenter_hold below) -- app_menu
    // itself stays whatever each profile already used it for (often a face button), so
    // wiring the real menu button in wouldn't be visible to games without also suppressing
    // it there, and games use ApplicationMenu for their own purposes (e.g. pausing).
    pub system_recenter: Action<bool, M>,
    pub a: Action<bool, M>,
    pub trigger_click: Action<bool, M>,
    pub squeeze_click: Action<bool, M>,
    pub trigger: Action<f32, M>,
    pub squeeze: Action<f32, M>,
    // This can be a stick or a trackpad, so we'll just call it "xy"
    pub main_xy: Action<xr::Vector2f, M>,
    pub main_xy_touch: Action<bool, M>,
    pub main_xy_click: Action<bool, M>,
    pub haptic: Action<xr::Haptic, M>,
    pub extra: M,
}

pub(super) type LegacyActions = Legacy<Actions>;
pub(super) type LegacyBindings = Legacy<Bindings>;

impl LegacyBindings {
    fn into_iter<'a>(
        self,
        actions: &'a LegacyActions,
        pose_data: &'a PoseData,
    ) -> impl Iterator<Item = xr::Binding<'a>> {
        macro_rules! bindings {
            ($begin:expr, $($field:ident),+$(,)?) => {
                $begin $(
                    .chain(
                        self.$field.into_iter().map(|path| xr::Binding::new(&actions.$field, path))
                    )
                )+
            }
        }

        // TODO: figure out how to automatically derive this...
        bindings![
            self.extra
                .grip_pose
                .into_iter()
                .map(|path| xr::Binding::new(&pose_data.grip, path)),
            app_menu,
            system_recenter,
            a,
            trigger_click,
            squeeze_click,
            trigger,
            squeeze,
            main_xy,
            main_xy_touch,
            main_xy_click,
            haptic,
        ]
    }
}

pub(super) struct LegacyActionData {
    pub set: xr::ActionSet,
    actions: LegacyActions,
}

impl LegacyActionData {
    pub fn new(instance: &xr::Instance, left_hand: xr::Path, right_hand: xr::Path) -> Self {
        debug!("creating legacy actions");
        let leftright = [left_hand, right_hand];

        let set = instance
            .create_action_set("xrizer-legacy-set", "XRizer Legacy Set", 0)
            .unwrap();

        let actions = LegacyActions {
            trigger_click: set
                .create_action("trigger-click", "Trigger Click", &leftright)
                .unwrap(),
            trigger: set.create_action("trigger", "Trigger", &leftright).unwrap(),
            squeeze: set.create_action("squeeze", "Squeeze", &leftright).unwrap(),
            app_menu: set
                .create_action("app-menu", "Application Menu", &leftright)
                .unwrap(),
            system_recenter: set
                .create_action("system-recenter", "System Recenter (internal)", &leftright)
                .unwrap(),
            a: set.create_action("a", "A Button", &leftright).unwrap(),
            squeeze_click: set
                .create_action("grip-click", "Grip Click", &leftright)
                .unwrap(),
            main_xy: set
                .create_action("main-joystick", "Main Joystick/Trackpad", &leftright)
                .unwrap(),
            main_xy_click: set
                .create_action("main-joystick-click", "Main Joystick Click", &leftright)
                .unwrap(),
            main_xy_touch: set
                .create_action("main-joystick-touch", "Main Joystick Touch", &leftright)
                .unwrap(),
            haptic: set.create_action("haptic", "Haptic", &leftright).unwrap(),
            extra: Actions,
        };

        Self { set, actions }
    }
}

#[cfg(test)]
mod tests {
    use crate::input::profiles::{
        knuckles::Knuckles, oculus_touch::OculusTouch, simple_controller::SimpleController,
    };
    use crate::input::tests::{Fixture, compare_pose};
    use crate::openxr_data::Hand;
    use openvr as vr;
    use openxr as xr;
    use std::sync::atomic::Ordering;

    #[repr(C)]
    #[derive(Default)]
    struct MyEvent {
        ty: u32,
        index: vr::TrackedDeviceIndex_t,
        age: f32,
        data: EventData,
    }

    // A small version of the VREvent_Data_t union - writing to this should not cause UB!
    #[repr(C)]
    union EventData {
        controller: vr::VREvent_Controller_t,
    }

    impl Default for EventData {
        fn default() -> Self {
            Self {
                controller: Default::default(),
            }
        }
    }

    const _: () = {
        use std::mem::offset_of;

        macro_rules! verify_offset {
            ($real:ident, $fake:ident) => {
                assert!(offset_of!(vr::VREvent_t, $real) == offset_of!(MyEvent, $fake));
            };
        }
        verify_offset!(eventType, ty);
        verify_offset!(trackedDeviceIndex, index);
        verify_offset!(eventAgeSeconds, age);
        verify_offset!(data, data);
    };

    #[test]
    fn no_legacy_input_before_session_setup() {
        let fixture = Fixture::new();

        let got_input = fixture.input.get_legacy_controller_state(
            1,
            &mut vr::VRControllerState_t::default(),
            std::mem::size_of::<vr::VRControllerState_t>() as _,
        );
        assert!(!got_input);

        fixture.input.frame_start_update();
        let got_input = fixture.input.get_legacy_controller_state(
            1,
            &mut vr::VRControllerState_t::default(),
            std::mem::size_of::<vr::VRControllerState_t>() as _,
        );
        assert!(!got_input);
    }

    fn legacy_input(
        get_action: impl FnOnce(&super::LegacyActions) -> openxr::sys::Action,
        ids: &[vr::EVRButtonId],
        touch: bool,
    ) {
        use fakexr::UserPath::*;
        let mut f = Fixture::new();
        f.input.openxr.restart_session();

        f.set_interaction_profile::<Knuckles>(LeftHand);
        f.set_interaction_profile::<Knuckles>(RightHand);
        f.input.frame_start_update();
        f.input.openxr.poll_events();
        let action = get_action(
            &f.input
                .openxr
                .session_data
                .get()
                .input_data
                .get_legacy_actions()
                .unwrap()
                .actions,
        );

        let get_state = |hand: fakexr::UserPath| {
            let mut state = vr::VRControllerState_t::default();
            assert!(f.input.get_legacy_controller_state(
                match hand {
                    LeftHand => 1,
                    RightHand => 2,
                },
                &mut state,
                std::mem::size_of_val(&state) as u32
            ));
            state
        };

        let get_event = || {
            let mut event = MyEvent::default();
            f.input
                .get_next_event(
                    std::mem::size_of_val(&event) as u32,
                    &mut event as *mut _ as *mut vr::VREvent_t,
                )
                .then_some(event)
        };

        let expect_event =
            |msg| get_event().unwrap_or_else(|| panic!("Expected to get an event ({msg})"));
        let expect_no_event = |msg| {
            let event = get_event();
            assert!(
                event.is_none(),
                "Got unexpected event: {} ({msg})",
                event.unwrap().ty
            );
        };

        let update_action_state = |left_state, right_state| {
            fakexr::set_action_state(action, fakexr::ActionState::Bool(left_state), LeftHand);
            fakexr::set_action_state(action, fakexr::ActionState::Bool(right_state), RightHand);
            f.input.frame_start_update();
        };

        let expect_press = |state: &vr::VRControllerState_t, expect: bool| {
            // The braces around state.ulButtonPressed are to force create a copy, because
            // VRControllerState_t is a packed struct and references to unaligned fields are undefined.
            let mask = if touch {
                state.ulButtonTouched
            } else {
                state.ulButtonPressed
            };

            match expect {
                true => {
                    let active_mask = ids
                        .iter()
                        .copied()
                        .fold(0, |val, id| val | super::button_mask_from_id(id));

                    assert_eq!(
                        mask, active_mask,
                        "Button not active - state: {mask:b} | button mask: {mask:b}"
                    );
                }
                false => {
                    assert_eq!(mask, 0, "Button should be inactive - state: {mask:b}");
                }
            }
        };

        let (active_event, inactive_event) = if touch {
            (
                vr::EVREventType::ButtonTouch as u32,
                vr::EVREventType::ButtonUntouch as u32,
            )
        } else {
            (
                vr::EVREventType::ButtonPress as u32,
                vr::EVREventType::ButtonUnpress as u32,
            )
        };

        let hands = [LeftHand, RightHand];

        while let Some(event) = get_event() {
            assert_eq!(event.ty, vr::EVREventType::TrackedDeviceActivated as u32);
        }

        for hand in hands {
            let state = get_state(hand);
            expect_press(&state, false);
            expect_no_event(format!("{hand:?}"));
        }

        // State change to true
        update_action_state(true, true);

        for (idx, hand) in hands.iter().copied().enumerate() {
            let idx = idx as u32 + 1;
            let state = get_state(hand);
            expect_press(&state, true);

            for id in ids {
                let event = expect_event(format!("{hand:?}"));
                assert_eq!(event.ty, active_event, "{hand:?}");
                assert_eq!(event.index, idx, "{hand:?}");
                assert_eq!(
                    unsafe { event.data.controller }.button,
                    *id as u32,
                    "{hand:?}"
                );
            }
        }

        // No frame update - no change
        for hand in hands {
            let state = get_state(hand);
            expect_press(&state, true);
            expect_no_event(format!("{hand:?}"));
        }

        // Frame update but no change
        f.input.frame_start_update();
        for hand in hands {
            let state = get_state(hand);
            expect_press(&state, true);
            expect_no_event(format!("{hand:?}"));
        }

        // State change to false
        update_action_state(false, false);

        for (idx, hand) in hands.iter().copied().enumerate() {
            let idx = idx as u32 + 1;
            let state = get_state(hand);
            expect_press(&state, false);

            for id in ids {
                let event = expect_event(format!("{id:?}"));
                assert_eq!(event.ty, inactive_event, "{hand:?}");
                assert_eq!(event.index, idx, "{hand:?}");
                assert_eq!(
                    unsafe { event.data.controller }.button,
                    *id as u32,
                    "{hand:?}"
                );
            }
        }

        // State change one hand
        update_action_state(true, false);

        let state = get_state(LeftHand);
        expect_press(&state, true);
        for id in ids {
            let event = expect_event(format!("{id:?}"));
            assert_eq!(event.ty, active_event, "{id:?}");
            assert_eq!(event.index, 1, "{id:?}");
            assert_eq!(
                unsafe { event.data.controller }.button,
                *id as u32,
                "{id:?}"
            );
        }

        let state = get_state(RightHand);
        expect_press(&state, false);
        expect_no_event("RightHand".to_string());
    }

    macro_rules! test_button {
        ($click:ident, $id:path $(| $other_id:path)*) => {
            paste::paste! {
                #[test]
                fn [<button_ $click>]() {
                    legacy_input(|actions| actions.$click.as_raw(), &[$id $(, $other_id)*], false);
                }
            }
        };
        ($click:ident, $id:path $(| $other_id:path)*, $touch:ident) => {
            test_button!($click, $id $(| $other_id)*);
            paste::paste! {
                #[test]
                fn [<button_ $touch>]() {
                    legacy_input(|actions| actions.$touch.as_raw(), &[$id $(, $other_id)*], true);
                }
            }
        };
    }

    test_button!(main_xy_click, vr::EVRButtonId::Axis0, main_xy_touch);
    test_button!(trigger_click, vr::EVRButtonId::SteamVR_Trigger);
    test_button!(app_menu, vr::EVRButtonId::ApplicationMenu);
    test_button!(
        squeeze_click,
        vr::EVRButtonId::Grip | vr::EVRButtonId::Axis2
    );
    test_button!(a, vr::EVRButtonId::A);

    // Regression test for the "legacy input goes permanently dead once a game loads an action
    // manifest" bug (see legacy.rs's module-level fix notes / docs/49 in the reverb-g2
    // project): get_legacy_controller_state used to unconditionally return false forever the
    // instant ANY manifest was loaded, even for titles that mix both APIs -- real SteamVR
    // tolerates that mix fine. This pins both halves of the fix: the call must keep
    // succeeding, AND the state it returns must be live (react to real input), not just a
    // permanently-true-but-zeroed struct.
    #[test]
    fn legacy_input_still_works_with_manifest() {
        let mut f = Fixture::new();

        f.input.openxr.restart_session();

        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::LeftHand);
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::RightHand);
        f.input.frame_start_update();
        f.input.openxr.poll_events();

        let mut state = vr::VRControllerState_t::default();
        assert!(f.input.get_legacy_controller_state(
            1,
            &mut state,
            std::mem::size_of_val(&state) as u32
        ));

        // Legacy was already attached above, so this forces a session restart internally
        // (SetActionManifestPath, input.rs) before loading the manifest on the fresh session.
        f.load_actions(c"actions.json");

        // The restart above is a genuinely new fake session, so (like a real runtime
        // re-announcing interaction profiles after a session is recreated) the harness needs
        // to be told about the controllers' profile again before device lookups will resolve.
        // fakexr only turns a pending profile change into a real event during sync_actions
        // (see fakexr's own sync_actions), so frame_start_update (which syncs the legacy set
        // now that a manifest is loaded, see load_action_manifest/frame_start_update) has to
        // run BEFORE poll_events can drain it and (re-)create the devices.
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::LeftHand);
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::RightHand);
        f.input.frame_start_update();
        f.input.openxr.poll_events();

        assert!(
            f.input.get_legacy_controller_state(
                1,
                &mut state,
                std::mem::size_of_val(&state) as u32
            ),
            "legacy controller state must still be served after a manifest is loaded"
        );

        // Confirm it's not just returning `true` over stale/zeroed data: drive a real button
        // press through the (freshly re-created, post-restart) legacy action and check it's
        // observed via the legacy API.
        let action = f
            .input
            .openxr
            .session_data
            .get()
            .input_data
            .get_legacy_actions()
            .unwrap()
            .actions
            .a
            .as_raw();
        fakexr::set_action_state(action, fakexr::ActionState::Bool(true), fakexr::UserPath::LeftHand);
        f.input.frame_start_update();

        assert!(f.input.get_legacy_controller_state(
            1,
            &mut state,
            std::mem::size_of_val(&state) as u32
        ));
        assert_eq!(
            { state.ulButtonPressed },
            super::button_mask_from_id(vr::EVRButtonId::A),
            "legacy button state should reflect real input after a manifest is loaded"
        );
    }

    // Regression/behavior test for the Menu/Home short-press pass-through (see
    // check_system_recenter_hold's doc comment). Drives the post-fired suppression directly
    // (see the comment inline below) instead of a real sleep or the XRIZER_RECENTER_HOLD_SECS
    // env var, which would race other tests running in parallel -- stays fast and
    // deterministic.
    #[test]
    fn menu_button_short_press_passes_through_then_suppressed_on_recenter() {
        let mut f = Fixture::new();
        f.input.openxr.restart_session();
        f.set_interaction_profile::<OculusTouch>(fakexr::UserPath::LeftHand);
        f.set_interaction_profile::<OculusTouch>(fakexr::UserPath::RightHand);
        f.input.frame_start_update();
        f.input.openxr.poll_events();

        let system_recenter = f
            .input
            .openxr
            .session_data
            .get()
            .input_data
            .get_legacy_actions()
            .unwrap()
            .actions
            .system_recenter
            .as_raw();

        // Press and hold the left controller's Menu button (OculusTouch only binds
        // system_recenter on the left -- see profiles::oculus_touch::legacy_bindings).
        fakexr::set_action_state(
            system_recenter,
            fakexr::ActionState::Bool(true),
            fakexr::UserPath::LeftHand,
        );
        f.input.frame_start_update();

        // Short hold so far: a game polling legacy state should see a normal press on the
        // System slot, and recenter must not have fired yet.
        let mut state = vr::VRControllerState_t::default();
        assert!(f.input.get_legacy_controller_state(
            1,
            &mut state,
            std::mem::size_of_val(&state) as u32
        ));
        assert_eq!(
            { state.ulButtonPressed },
            super::button_mask_from_id(vr::EVRButtonId::System),
            "a short Menu press must pass through to the game"
        );
        assert!(!f.input.system_recenter_fired.load(Ordering::Relaxed));

        // Simulate recenter having just fired. fakexr doesn't implement view-space locate,
        // so actually driving a real 3s+ hold through reset_tracking_space isn't possible in
        // this harness (see reset_tracking_space -> view_space.locate) -- setting the flag
        // directly and re-running check_system_recenter_hold exercises the same suppression
        // logic that runs once `fired` is set, which is the part specific to this feature
        // (the hold-timing/reset_tracking_space call itself is pre-existing, untouched code).
        f.input.system_recenter_fired.store(true, Ordering::Relaxed);
        f.input.check_system_recenter_hold();

        // The instant recenter fires, the game must stop seeing the button as pressed, even
        // though it's still physically held -- this is what avoids the original bug (games
        // getting stuck in their own paused/menu state for the whole hold duration).
        let mut state = vr::VRControllerState_t::default();
        assert!(f.input.get_legacy_controller_state(
            1,
            &mut state,
            std::mem::size_of_val(&state) as u32
        ));
        assert_eq!(
            { state.ulButtonPressed },
            0,
            "menu button must be reported released once recenter has fired"
        );

        // Release the physical button -- the recenter latch should reset for next time.
        fakexr::set_action_state(
            system_recenter,
            fakexr::ActionState::Bool(false),
            fakexr::UserPath::LeftHand,
        );
        f.input.frame_start_update();
        assert!(!f.input.system_recenter_fired.load(Ordering::Relaxed));
    }

    #[test]
    fn poses_updated() {
        use fakexr::UserPath::*;
        let mut f = Fixture::new();
        f.input.openxr.restart_session();
        f.set_interaction_profile::<SimpleController>(LeftHand);
        f.set_interaction_profile::<SimpleController>(RightHand);
        f.input.frame_start_update();
        f.input.openxr.poll_events();

        fakexr::set_grip(f.raw_session(), LeftHand, xr::Posef::IDENTITY);
        fakexr::set_grip(f.raw_session(), RightHand, xr::Posef::IDENTITY);
        f.input.frame_start_update();

        let seated_origin = vr::ETrackingUniverseOrigin::Seated;
        let left_pose = f.input.get_controller_pose(Hand::Left, Some(seated_origin));
        compare_pose(
            xr::Posef::IDENTITY,
            left_pose.unwrap().mDeviceToAbsoluteTracking.into(),
        );
        compare_pose(
            xr::Posef::IDENTITY,
            f.input
                .get_controller_pose(Hand::Right, Some(seated_origin))
                .unwrap()
                .mDeviceToAbsoluteTracking
                .into(),
        );

        let new_pose = xr::Posef {
            position: xr::Vector3f {
                x: 0.5,
                y: 0.5,
                z: 0.5,
            },
            orientation: xr::Quaternionf::IDENTITY,
        };

        fakexr::set_grip(f.raw_session(), LeftHand, new_pose);
        fakexr::set_grip(f.raw_session(), RightHand, new_pose);
        f.input.frame_start_update();
        compare_pose(
            new_pose,
            f.input
                .get_controller_pose(Hand::Left, Some(seated_origin))
                .unwrap()
                .mDeviceToAbsoluteTracking
                .into(),
        );
        compare_pose(
            new_pose,
            f.input
                .get_controller_pose(Hand::Right, Some(seated_origin))
                .unwrap()
                .mDeviceToAbsoluteTracking
                .into(),
        );
    }

    #[test]
    fn init_controller_state_on_failure() {
        let f = Fixture::new();
        f.load_actions(c"actions.json");
        f.input.frame_start_update();

        let mut state = std::mem::MaybeUninit::<vr::VRControllerState_t>::uninit();
        assert!(!f.input.get_legacy_controller_state(
            0,
            state.as_mut_ptr(),
            std::mem::size_of_val(&state) as u32
        ));

        let state = unsafe { state.assume_init() };
        assert_eq!({ state.ulButtonPressed }, 0);
    }

    #[test]
    fn legacy_haptic() {
        let mut f = Fixture::new();
        f.input.openxr.restart_session();
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::LeftHand);
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::RightHand);
        f.input.openxr.poll_events();
        f.input.frame_start_update();

        f.input.openxr.poll_events();
        f.input.frame_start_update();
        let haptic = f
            .input
            .openxr
            .session_data
            .get()
            .input_data
            .get_legacy_actions()
            .unwrap()
            .actions
            .haptic
            .as_raw();

        assert!(!fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::LeftHand
        ));
        assert!(!fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::RightHand
        ));

        f.input.legacy_haptic(1, 0, 3000);
        assert!(fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::LeftHand
        ));

        f.input.legacy_haptic(2, 0, 3000);
        assert!(fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::RightHand
        ));
    }

    #[test]
    fn legacy_haptic_with_action_manifest() {
        let mut f = Fixture::new();
        f.load_actions(c"actions.json");
        f.input.openxr.restart_session();
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::LeftHand);
        f.set_interaction_profile::<SimpleController>(fakexr::UserPath::RightHand);
        f.input.openxr.poll_events();
        f.input.frame_start_update();

        f.input.openxr.poll_events();
        f.input.frame_start_update();

        let haptic = f
            .input
            .openxr
            .session_data
            .get()
            .input_data
            .get_loaded_actions()
            .unwrap()
            .haptic_action
            .as_raw();

        assert!(!fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::LeftHand
        ));
        assert!(!fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::RightHand
        ));

        f.input.legacy_haptic(1, 0, 3000);
        assert!(fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::LeftHand
        ));

        f.input.legacy_haptic(2, 0, 3000);
        assert!(fakexr::is_haptic_activated(
            haptic,
            fakexr::UserPath::RightHand
        ));
    }
}
