# Shortcut metadata and account ownership

SLSsteam supplies an in-memory metadata bridge, **not** a cached SteamID. CloudRedirect owns live account verification and provider authorization. The shortcut keeps its own high-bit AppID and launch configuration. No package, ownership or appinfo record is created for Cloud.

## Activation

On Linux SteamRT64, `la_objopen` observes the first main-namespace `steamclient.so` mapping only when `cloud_redirect.so` was already loaded there. `NativeShortcutMetadata` validates the client image before installing the default-to-stock metadata readers. The `slsteam_shortcut_metadata_v1` handoff accepts callbacks only for that client mapping. Without the handoff, existing Steam values are returned. The bridge covers the detached UFS tree plus both widths of the quota and maximum-file-count queries. Supplying only the 64-bit limit allows discovery but not file admission.

CloudRedirect validates `steamclient.so` (`92e5aed05c3e828996e0c7c97a9b2aad41802df9`) and `steamui.so` (`a29b8466e72f386c535cf96e697b8cc40956e968`), pins the required images and checks its provider and native transport. It binds the metadata, Play and details callbacks only when the live account matches its transport account. Missing dependencies, unexpected builds, offline mode and mismatched accounts do not enable new shortcut transfers.

## Session lifetime

`NativeShortcutAccount` samples the current global user on Steam's engine dispatcher, using the original logged-on state and public individual account identity. An IPC ownership pointer, `loginusers.vdf`, cached app-specific IDs and arriving network packets are not authoritative. Other threads request a sample from a subsequent frame and time out if it does not arrive. No native user pointer is exported to workers.

A change to the observed global handle or account, including loss of authentication, advances the session generation. CloudRedirect checks the account, generation, registered shortcut, folder alias, opt-in revision and transport again at transfer and publication boundaries. A new login cannot complete a prior generation's batch. In-memory rule trees remain valid for existing borrowers until process exit. Shutdown revokes new grants and callback publication; if a tree has been published, the pinned transport continues classifying shortcut traffic until exit rather than passing it to Valve.

## Validation

From `components/slsteam-moon`, run `make -f build.mk test-native-shortcut-metadata test-audit-symbols` and optionally `./bin/test-native-shortcut-metadata /path/to/steamrt64/steamclient.so`. CloudRedirect also has `linux_native_shortcut_account_tests`, `linux_native_shortcut_launch_tests`, `linux_native_shortcut_ufs_tests` and `linux_native_shortcut_roundtrip_tests` for the associated boundaries. The [integration notes](../../cloudredirect-moon/test/native_shortcut_cloud.md) describe the guarded connected tests and limitations. Never use an unguarded connected profile to exercise the bridge.
