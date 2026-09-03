mod actions;
mod bindings;
mod context;

pub(super) use actions::ControllerType;
pub(super) use bindings::{ClickThresholdParams, GrabParameters};

use crate::input::InteractionProfile;
use crate::input::action_manifest::context::BindingsLoadContext;
use crate::input::legacy::LegacyActionData;
use crate::input::profiles::LegalPathsT;
use crate::input::{ActionKey, Input, PoseData, profiles::RunWithProfile, skeletal::SkeletalInputActionData};
use crate::openxr_data::{self, Hand, SessionData};
use log::{debug, error, info, warn};
use openvr as vr;
use openxr as xr;
use slotmap::{SecondaryMap, SlotMap};
use std::collections::{HashMap, HashSet};
use std::env::current_dir;
use std::path::{Path, PathBuf};

fn action_map_to_secondary<T>(
    act_guard: &mut SlotMap<ActionKey, super::Action>,
    map: HashMap<String, T>,
) -> SecondaryMap<ActionKey, T> {
    map.into_iter()
        .map(|(name, action)| {
            let key = act_guard
                .iter()
                .find_map(|(key, super::Action { path })| (*path == name).then_some(key))
                .unwrap_or_else(|| act_guard.insert(super::Action { path: name }));

            (key, action)
        })
        .collect()
}

impl<C: openxr_data::Compositor> Input<C> {
    pub(super) fn load_action_manifest(
        &self,
        session_data: &SessionData,
        manifest_path: &Path,
    ) -> Result<(), vr::EVRInputError> {
        match self.loaded_actions_path.get() {
            Some(p) => {
                assert_eq!(p, manifest_path);
                if session_data.input_data.actions.get().is_some() {
                    return Ok(());
                }
            }
            None => {
                // Note: legacy actions being already attached is no longer an error here --
                // they can coexist with a manifest (see get_or_create_legacy_action_data below).
                // A manifest specifically already being loaded with no `loaded_actions_path`
                // set would mean this function's own invariant (always set the path before
                // storing manifest actions, below) was violated somewhere -- still worth
                // catching.
                if session_data.input_data.actions.get().is_some() {
                    error!("Manifest actions are already loaded!");
                    return Err(vr::EVRInputError::MismatchedActionManifest);
                }
                self.loaded_actions_path
                    .set(manifest_path.to_path_buf())
                    .unwrap();
            }
        }

        let data = std::fs::read(manifest_path).map_err(|e| {
            error!("Failed to read manifest {}: {e}", manifest_path.display());
            vr::EVRInputError::InvalidParam
        })?;

        let manifest: actions::ActionManifest = serde_json::from_slice(&data).map_err(|e| {
            error!("Failed to parse action manifest: {e}");
            vr::EVRInputError::InvalidParam
        })?;

        // TODO: support non english localization?
        let english = manifest
            .localization
            .and_then(|l| l.into_iter().find(|l| l.language_tag == "en_US"));

        let mut sets = actions::load_action_sets(
            &self.openxr.instance,
            english.as_ref(),
            manifest.action_sets,
        )?;
        debug!("Loaded {} action sets.", sets.len());

        let left_hand_subaction_path = self.get_subaction_path(Hand::Left);
        let right_hand_subaction_path = self.get_subaction_path(Hand::Right);

        let actions = actions::load_actions(
            &self.openxr.instance,
            english.as_ref(),
            &mut sets,
            manifest.actions,
            left_hand_subaction_path,
            right_hand_subaction_path,
        )?;
        debug!("Loaded {} actions.", actions.len());

        let skeletal_input = session_data
            .input_data
            .estimated_skeleton_actions
            .get_or_init(|| {
                SkeletalInputActionData::new(
                    &self.openxr.instance,
                    left_hand_subaction_path,
                    right_hand_subaction_path,
                )
            });

        // See Input::frame_start_update for the explanation of this.
        let info_set = self
            .openxr
            .instance
            .create_action_set("xrizer-info-set", "XRizer info set", 0)
            .unwrap();
        let info_action = info_set
            .create_action::<bool>("xrizer-info-action", "XRizer info action", &[])
            .unwrap();
        // Generate an action set & action for handling haptic pulses.
        // See `System::TriggerHapticPulse` & `Input::legacy_haptic`.
        let haptic_set = self
            .openxr
            .instance
            .create_action_set("xrizer-haptic-set", "XRizer haptic set", 0)
            .unwrap();
        let haptic_action = haptic_set
            .create_action::<xr::Haptic>(
                "xrizer-haptic-action",
                "XRizer haptic action",
                &[self.subaction_paths.left, self.subaction_paths.right],
            )
            .unwrap();

        // Legacy action data (menu/trigger/squeeze/xy/the dedicated recenter-hold action/etc)
        // is needed BEFORE we suggest any manifest bindings below, not after: a profile that
        // both the manifest and legacy want bindings for must get exactly ONE
        // suggest_interaction_profile_bindings call carrying the union of both, since a
        // second call for the same profile REPLACES the first rather than merging with it
        // (see get_or_create_legacy_action_data's doc comment -- this is the xrizer patch
        // 0004 clobber this reordering fixes). Idempotent: if legacy was already attached in
        // an EARLIER session generation (a game used legacy first, then called
        // SetActionManifestPath), SetActionManifestPath already forced a session restart
        // before calling us, so there's nothing stale to carry over here -- this always
        // creates a fresh one for the new session.
        let legacy = self.get_or_create_legacy_action_data(&session_data.input_data);
        let pose_data = session_data.input_data.pose_data.get().unwrap();

        let mut binding_context = context::BindingsLoadContext::new(
            &sets,
            actions,
            &pose_data.grip,
            &info_action,
            &haptic_action,
            skeletal_input,
        );

        // Profiles load_bindings suggests bindings for below, with this session's legacy
        // bindings folded into the SAME call (see load_bindings_for_profile) -- the
        // suggest_legacy_bindings_except call further down must skip re-suggesting these.
        let mut manifest_bound_profiles: HashSet<&'static str> = HashSet::new();

        self.load_bindings(
            manifest_path.parent().unwrap(),
            manifest.default_bindings,
            &mut binding_context,
            legacy,
            pose_data,
            &mut manifest_bound_profiles,
        );

        let context::BindingsLoadContext {
            actions,
            extra_actions,
            per_profile_bindings,
            per_profile_pose_bindings,
            ..
        } = binding_context;

        // Fold the legacy action set into this SAME attach call: xrAttachSessionActionSets is
        // call-once per session, so this is the only chance to have both live together. This
        // is what keeps GetControllerState/GetControllerStateWithPose working for titles that
        // load a manifest but still poll legacy state per-frame for some/all of their input
        // (e.g. a defensively-registered stub manifest alongside real hellovr-style legacy
        // polling) -- see get_or_create_legacy_action_data and get_legacy_controller_state.
        //
        // Suggest legacy-only bindings for every OTHER supported profile (Vive, Knuckles,
        // SimpleController, ...) that the manifest above didn't already cover -- e.g. a game
        // whose manifest only ships touch_controller bindings still gets legacy-only
        // GetControllerState on a Vive wand. Profiles the manifest DID cover were already
        // suggested, with legacy bindings merged in, by load_bindings_for_profile above; must
        // NOT re-suggest those here, or this call would silently replace that merged one.
        self.suggest_legacy_bindings_except(legacy, pose_data, &manifest_bound_profiles);

        let xr_sets: Vec<_> = sets
            .values()
            .chain([
                &pose_data.set,
                &info_set,
                &haptic_set,
                &skeletal_input.set,
                &legacy.set,
            ])
            .collect();
        session_data.session.attach_action_sets(&xr_sets).unwrap();

        // Try forcing an interaction profile now; also do the legacy set's first sync here
        // rather than waiting for the next frame_start_update, so legacy state is valid the
        // instant a game calls GetControllerState even before its first WaitGetPoses.
        session_data
            .session
            .sync_actions(&[
                xr::ActiveActionSet::new(&info_set),
                xr::ActiveActionSet::new(&legacy.set),
            ])
            .unwrap();

        // Transform actions and sets into maps
        // If the application has already requested the handle for an action/set, we need to
        // reuse the corresponding slot. Otherwise just create a new one.
        let mut set_guard = self.set_map.write().unwrap();
        let sets: SecondaryMap<_, _> = sets
            .into_iter()
            .map(|(set_name, set)| {
                // This function is only called when loading the action manifest, and most games
                // don't have a ton of actions, so a linear search through the map is probably fine.
                let key = set_guard
                    .iter()
                    .find_map(|(key, set_path)| (*set_path == set_name).then_some(key))
                    .unwrap_or_else(|| set_guard.insert(set_name));
                (key, set)
            })
            .collect();

        let mut act_guard = self.action_map.write().unwrap();
        let actions = action_map_to_secondary(&mut act_guard, actions);
        let extra_actions = action_map_to_secondary(&mut act_guard, extra_actions);

        let mut actions_with_custom_bindings = HashSet::new();
        let per_profile_bindings = per_profile_bindings
            .into_iter()
            .map(|(k, v)| {
                (k, {
                    v.into_iter()
                        .map(|(name, actions)| {
                            let key = act_guard
                                .iter()
                                .find_map(|(key, super::Action { path })| {
                                    (*path == name).then_some(key)
                                })
                                .unwrap_or_else(|| {
                                    act_guard.insert(super::Action { path: name.clone() })
                                });

                            actions_with_custom_bindings.insert(key);

                            (key, actions)
                        })
                        .collect()
                })
            })
            .collect();

        let per_profile_pose_bindings = per_profile_pose_bindings
            .into_iter()
            .map(|(k, v)| (k, action_map_to_secondary(&mut act_guard, v)))
            .collect();

        let loaded = super::ManifestLoadedActions {
            sets,
            actions,
            actions_with_custom_bindings,
            extra_actions,
            per_profile_bindings,
            per_profile_pose_bindings,
            _info_action: info_action,
            info_set,
            haptic_action,
            haptic_set,
        };

        session_data
            .input_data
            .actions
            .set(loaded)
            .unwrap_or_else(|_| unreachable!());
        Ok(())
    }
}

impl<C: openxr_data::Compositor> Input<C> {
    fn load_bindings(
        &self,
        parent_path: &Path,
        bindings: Vec<actions::DefaultBindings>,
        context: &mut context::BindingsLoadContext,
        legacy: &LegacyActionData,
        pose_data: &PoseData,
        covered_profiles: &mut HashSet<&'static str>,
    ) {
        let mut it = bindings.into_iter().peekable();
        while let Some(actions::DefaultBindings {
            binding_url,
            controller_type,
        }) = it.next()
        {
            let custom_path = if let Ok(custom_dir) = std::env::var("XRIZER_CUSTOM_BINDINGS_DIR") {
                PathBuf::from(custom_dir)
            } else {
                current_dir().unwrap().join("xrizer")
            }
            .join(format!("{controller_type:?}.json").to_lowercase());
            let bindings_path = match custom_path.exists() {
                true => custom_path,
                false => parent_path.join(binding_url),
            };
            debug!(
                "Reading bindings for {controller_type:?} (at {})",
                bindings_path.display()
            );

            let data = match std::fs::read(bindings_path) {
                Ok(data) => data,
                Err(e) => {
                    error!("Couldn't load bindings for {controller_type:?}: {e}");
                    continue;
                }
            };

            let bindings = match serde_json::from_slice(&data) {
                Ok(bindings) => bindings,
                Err(e) => {
                    error!("Failed to parse bindings for {controller_type:?}: {e}");
                    continue;
                }
            };

            match controller_type {
                actions::ControllerType::Unknown(ref other) => {
                    info!("Ignoring bindings for unknown profile {other}")
                }
                ref other => {
                    let mut runner = Runner(
                        self,
                        context,
                        bindings,
                        legacy,
                        pose_data,
                        &mut *covered_profiles,
                    );
                    other.run_for_profile(&mut runner);

                    // lifetime moment
                    struct Runner<'a, 'b, 'c, 'd, C: openxr_data::Compositor>(
                        &'a Input<C>,
                        &'b mut BindingsLoadContext<'c>,
                        bindings::Bindings,
                        &'a LegacyActionData,
                        &'a PoseData,
                        &'d mut HashSet<&'static str>,
                    );
                    impl<C: openxr_data::Compositor> RunWithProfile for Runner<'_, '_, '_, '_, C> {
                        fn run<P: super::InteractionProfile>(&mut self) {
                            if let Some(mut context) = self.1.for_profile::<C, P>(self.0) {
                                self.0.load_bindings_for_profile::<P>(
                                    &self.2.bindings,
                                    &mut context,
                                    self.3,
                                    self.4,
                                );
                                self.5.insert(P::profile_path());
                            } else {
                                warn!(
                                    "Couldn't create context for profile {}?",
                                    std::any::type_name::<P>()
                                );
                            }
                        }
                    }
                }
            }

            while let Some(b) = it.next_if(|b| b.controller_type == controller_type) {
                info!("skipping bindings in {:?}", b.binding_url);
            }
        }
    }

    fn load_bindings_for_profile<P: InteractionProfile>(
        &self,
        bindings: &HashMap<String, bindings::ActionSetBinding>,
        context: &mut context::BindingsProfileLoadContext<'_>,
        legacy: &LegacyActionData,
        pose_data: &PoseData,
    ) {
        info!("loading bindings for {}", P::profile_path());

        let conv = super::profiles::InputToXrPath::new(&self.openxr.instance);
        let legacy_bindings = P::legacy_bindings(&conv);
        let skeletal_bindings = P::skeletal_input_bindings(&conv);
        let profile_path = self
            .openxr
            .instance
            .string_to_path(P::profile_path())
            .unwrap();
        let path_validator = |path| {
            <P::LegalPaths as LegalPathsT>::is_legal(path)
                .then_some(path)
                .or_else(|| P::translate_path(path))
        };

        for (action_set_name, bindings) in bindings.iter() {
            let Some(set) = context.get_action_set(action_set_name) else {
                warn!("Action set {action_set_name} missing.");
                continue;
            };

            let set = set.clone();

            if let Some(bindings) = &bindings.haptics {
                bindings::handle_haptic_bindings(&self.openxr.instance, context, bindings);
            }

            if let Some(bindings) = &bindings.poses {
                bindings::handle_pose_bindings(context, bindings);
            }

            if let Some(bindings) = &bindings.skeleton {
                bindings::handle_skeleton_bindings(context, bindings);
            }

            bindings::handle_sources(
                &path_validator,
                context,
                action_set_name,
                &set,
                &bindings.sources,
            );
        }

        let info_action_binding = *legacy_bindings
            .trigger_click
            .first()
            .unwrap_or_else(|| panic!("Missing trigger_click binding for {}", P::profile_path()));
        let mut bindings: Vec<xr::Binding<'_>> = context
            .bindings
            .iter()
            .map(|(name, path)| {
                use super::ActionData::*;
                let path = *path;
                match context
                    .actions
                    .get(name)
                    .unwrap_or_else(|| panic!("Couldn't find data for action {name}"))
                {
                    Bool(action) => xr::Binding::new(action, path),
                    Vector1 { action, .. } => xr::Binding::new(action, path),
                    Vector2 { action, .. } => xr::Binding::new(action, path),
                    Haptic(action) => xr::Binding::new(action, path),
                    Skeleton { .. } | Pose => unreachable!(),
                }
            })
            .chain(
                legacy_bindings
                    .extra
                    .grip_pose
                    .into_iter()
                    .map(|path| xr::Binding::new(context.grip_action, path)),
            )
            .chain(std::iter::once(xr::Binding::new(
                context.info_action,
                info_action_binding,
            )))
            .chain(
                legacy_bindings
                    .haptic
                    .into_iter()
                    .map(|path| xr::Binding::new(context.haptic_action, path)),
            )
            .chain(skeletal_bindings.binding_iter(&context.skeletal_input.actions))
            .collect();

        // Fold this profile's legacy-action bindings (app_menu, trigger_click,
        // system_recenter, xy, haptic, grip pose, ...) into this SAME suggest call, rather
        // than leaving them to a second, separate suggest_interaction_profile_bindings call
        // for this profile later (suggest_legacy_bindings_except, called from
        // load_action_manifest right after load_bindings returns, explicitly skips any
        // profile already covered here for exactly this reason). A second call for the same
        // profile REPLACES this one instead of merging with it -- that clobber is the xrizer
        // patch 0004 regression: every manifest action ended up with zero bound sources
        // because the legacy-only suggest used to run, for every profile, right after this
        // one returned.
        bindings.extend(self.legacy_bindings_for_profile::<P>(legacy, pose_data));

        self.openxr
            .instance
            .suggest_interaction_profile_bindings(profile_path, &bindings)
            .unwrap_or_else(|e| {
                panic!(
                    "Couldn't suggest profile bindings for {}: {e}",
                    std::any::type_name::<P>()
                )
            });
        debug!(
            "suggested {} bindings for {}",
            bindings.len(),
            P::profile_path()
        );
    }
}
