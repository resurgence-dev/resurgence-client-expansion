#pragma once

#include <cstdint>
#include <string>
#include <vector>

/*
	The safety layer for components that rely on engine internals (docs/rcx-engine-hooks-design.md, The safety
	layer). Each such feature names the game DLLs it depends on; at load the module fingerprints them from their
	files (PE TimeDateStamp, SizeOfImage and a SHA-256 of .text) and keeps the feature off, with a reason in
	rcx.Disabled(), unless the fingerprints match a clearance compiled into this build. Kill switches on top:
	the launcher's policy file (lua/bin/rcx_policy.json), the crash latch (rcx_state/armed_<feature>), any
	server's Lua (off only, for the session) and the player's rcx_<feature> convar (in the core).
*/
namespace rcx::engine
{
	struct DllFingerprint
	{
		std::string name;
		uint32_t timeDateStamp = 0;
		uint32_t sizeOfImage = 0;
		std::string textHash;
		std::string error;
	};

	struct FeatureBuild
	{
		std::string feature;
		std::string key;
		bool cleared = false;
		bool latched = false;
		std::vector<DllFingerprint> dlls;
	};

	// Registers an engine feature with the core and runs its build check, the policy file and the crash latch.
	// `dlls` are file names in the game's bin/win64. Call once per feature, at module open.
	void RegisterEngineFeature(const char* feature, const std::vector<std::string>& dlls);

	// A feature that hooks Windows' own DLLs rather than the game's (vr_detours patches d3d9.dll): no build
	// clearance, since those change with every Windows update, but the policy file, the crash latch and the
	// player's convar apply as for an engine feature.
	void RegisterSystemFeature(const char* feature);

	std::vector<FeatureBuild> GetBuilds();
	bool IsEngineFeature(const std::string& feature);

	// The crash latch: Arm writes rcx_state/armed_<feature> before the feature first touches the engine, and
	// DisarmAll removes every file this session wrote, at the module's clean close. A file found at the next load
	// keeps the feature off until ClearLatch (the player's options) removes it.
	bool Arm(const char* feature);
	void DisarmAll();

	// Removes one feature's latch file this session wrote, once the risky step it guarded is over (vr_device_scan
	// after the scan, vr_detours after the hooks have run cleanly), so a crash later in the session doesn't keep it
	// off at the next load.
	void Disarm(const char* feature);
	bool ClearLatch(const std::string& feature, std::string& reason);

	// Lua's off switch (rcx.engine.Disable): the feature stays off for the rest of this Lua state, Unlatch included.
	void DisableForSession(const std::string& feature, const std::string& reason);

	// ClearLatch, then the feature's guard again for this Lua state (its build clearance, the policy file read
	// afresh, Lua's off switch), so the next call that installs it can. False with a reason when the latch can't be
	// removed or something other than the latch keeps the feature off; the player's convar is the caller's to check.
	bool Unlatch(const std::string& feature, std::string& reason);

#ifdef RCX_ENGINE_GUARD_TEST
	// Only in rcx_engine_guard_test (CMakeLists.txt defines RCX_ENGINE_GUARD_TEST for that target alone; the module
	// never has these): a clearance for a fingerprint the test read, so the guard is tested on any game build, and
	// whether a fingerprint is one of the compiled clearances, for the test's status line.
	void AddTestClearance(const char* feature, const DllFingerprint& print);
	bool IsCompiledClearance(const char* feature, const DllFingerprint& print);
#endif
}
