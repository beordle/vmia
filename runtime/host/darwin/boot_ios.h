#ifndef VMIA_HOST_DARWIN_BOOT_IOS_H
#define VMIA_HOST_DARWIN_BOOT_IOS_H

// Entry point for `vmia boot-ios [OPTIONS]`.
// Auto-discovers the host's iOS Simulator RuntimeRoot and dyld_sim_shared_cache_arm64,
// generates launchd_bootstrap.plist with VMIASimFramebuffer / VMIASimHID wired in, and
// launches launchd_sim through vmia run.
int role_boot_ios(int argc, char **argv);

#endif
