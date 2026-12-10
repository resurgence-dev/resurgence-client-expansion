/*
	The engine safety layer's checks outside the game (src/engine/engine_guard.cpp): the build check refuses a DLL
	that isn't loaded, keeps a feature off on a build it has no clearance for or a near miss of one (a hash digit or the image size off),
	clears it when only the PE stamp differs (rows match on name, size and .text hash), and clears this
	game's DLLs (mapped from bin/win64 without running them) once given a clearance for the fingerprints it read, so
	it passes on any game build, cleared or not (PERF-20); then the policy file, a revoked build key and the crash
	latch each turn the feature off, and a new load resets what the last one found. Prints a "status:" line saying
	whether the compiled clearances cover this game build; that is information, not a failure. Uses rcx_policy.json and rcx_state/ next to this exe (builds/win64/tests/) and removes them.
	Exits non-zero on any failure. Pass the game's bin/win64 folder as the first argument.
*/
#include <cstdio>
#include <fstream>
#include <string>

#include <windows.h>

#include "core/core.h"
#include "engine/engine_guard.h"

namespace rcx::core
{
	const char* const kVersion = "engine_guard_test";
}

namespace
{
	int failures = 0;

	void Check(bool passed, const char* what, const std::string& detail = std::string())
	{
		std::printf("%s %s%s%s\n", passed ? "ok  " : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());

		if (!passed)
		{
			failures += 1;
		}
	}

	std::string Reason(const char* feature)
	{
		std::string reason;
		return rcx::core::IsFeatureDisabled(feature, &reason) ? reason : std::string();
	}

	rcx::engine::FeatureBuild Build(const char* feature)
	{
		for (const rcx::engine::FeatureBuild& build : rcx::engine::GetBuilds())
		{
			if (build.feature == feature)
			{
				return build;
			}
		}

		return rcx::engine::FeatureBuild{};
	}

	void Register()
	{
		rcx::engine::RegisterEngineFeature("mesh_combine", {"engine.dll", "datacache.dll", "studiorender.dll"});
	}

	void WritePolicy(const std::wstring& path, const std::string& text)
	{
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		file << text;
	}
}

int wmain(int argc, wchar_t** argv)
{
	if (argc < 2)
	{
		std::printf("usage: rcx_engine_guard_test <game bin/win64 folder>\n");
		return 2;
	}

	std::wstring bin = argv[1];
	std::wstring folder = rcx::core::GetModuleFolder();
	std::wstring policy = folder + L"rcx_policy.json";
	std::wstring latch = folder + L"rcx_state\\armed_mesh_combine";
	DeleteFileW(policy.c_str());
	DeleteFileW(latch.c_str());

	Register();
	Check(Reason("mesh_combine").find("not loaded") != std::string::npos, "off while the game's DLLs aren't loaded", Reason("mesh_combine"));
	Check(!Build("mesh_combine").cleared, "not cleared while the game's DLLs aren't loaded");

	for (const wchar_t* name : {L"engine.dll", L"datacache.dll", L"studiorender.dll"})
	{
		std::wstring path = bin + L"\\" + name;
		HMODULE module = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
		Check(module != nullptr, "mapped a game DLL without running it");
	}

	Register();
	rcx::engine::FeatureBuild build = Build("mesh_combine");
	Check(build.dlls.size() == 3 && build.dlls[0].textHash.size() == 64 && build.dlls[0].error.empty(), "three fingerprints with full hashes");

	if (build.dlls.size() != 3 || build.dlls[0].textHash.empty())
	{
		std::printf("%d failure(s)\n", failures);
		return 1;
	}

	bool compiled = !build.dlls.empty();

	for (const rcx::engine::DllFingerprint& print : build.dlls)
	{
		compiled = compiled && rcx::engine::IsCompiledClearance("mesh_combine", print);
	}

	Check(build.cleared == compiled, "cleared exactly when the compiled clearances cover this build", build.key);

	if (compiled)
	{
		std::printf("status: this game build is cleared: engine features can turn on (%s)\n", build.key.c_str());
	}
	else
	{
		std::printf("status: this game build isn't cleared: engine features stay off until it is re-cleared (%s)\n", build.key.c_str());
		Check(Reason("mesh_combine").find("wasn't cleared") != std::string::npos, "an uncleared build keeps the feature off", Reason("mesh_combine"));
	}

	rcx::engine::RegisterEngineFeature("guard_test_uncleared", {"engine.dll"});
	Check(Reason("guard_test_uncleared").find("wasn't cleared") != std::string::npos, "a feature with no clearance stays off", Reason("guard_test_uncleared"));

	rcx::engine::DllFingerprint nearMiss = build.dlls[0];
	nearMiss.textHash[0] = nearMiss.textHash[0] == '0' ? '1' : '0';
	rcx::engine::AddTestClearance("guard_test_near", nearMiss);
	rcx::engine::RegisterEngineFeature("guard_test_near", {"engine.dll"});
	Check(Reason("guard_test_near").find("wasn't cleared") != std::string::npos, "a clearance one hash digit off keeps it off", Reason("guard_test_near"));

	rcx::engine::DllFingerprint restamped = build.dlls[0];
	restamped.timeDateStamp += 1;
	rcx::engine::AddTestClearance("guard_test_stamp", restamped);
	rcx::engine::RegisterEngineFeature("guard_test_stamp", {"engine.dll"});
	Check(Reason("guard_test_stamp").empty(), "a clearance whose stamp differs but whose size and hash match clears it", Reason("guard_test_stamp"));

	rcx::engine::DllFingerprint resized = build.dlls[0];
	resized.sizeOfImage += 0x1000;
	rcx::engine::AddTestClearance("guard_test_size", resized);
	rcx::engine::RegisterEngineFeature("guard_test_size", {"engine.dll"});
	Check(Reason("guard_test_size").find("wasn't cleared") != std::string::npos, "a clearance with another image size keeps it off", Reason("guard_test_size"));

	rcx::engine::AddTestClearance("guard_test_partial", build.dlls[0]);
	rcx::engine::RegisterEngineFeature("guard_test_partial", {"engine.dll", "datacache.dll"});
	Check(Reason("guard_test_partial").find("datacache.dll") != std::string::npos, "every DLL must match, not just one", Reason("guard_test_partial"));

	for (const rcx::engine::DllFingerprint& print : build.dlls)
	{
		rcx::engine::AddTestClearance("mesh_combine", print);
	}

	Register();
	build = Build("mesh_combine");
	Check(build.cleared, "cleared once a clearance matches this build", build.key);
	Check(Reason("mesh_combine").empty(), "on after a new load resets the last one's reason", Reason("mesh_combine"));

	WritePolicy(policy, "{\"disabled\": [\"other\", \"mesh_combine\"], \"revoked\": []}");
	Register();
	Check(Reason("mesh_combine").find("policy") != std::string::npos, "the policy file's disabled list turns it off", Reason("mesh_combine"));

	WritePolicy(policy, "{\"disabled\": [\"all\"]}");
	Register();
	Check(Reason("mesh_combine").find("policy") != std::string::npos, "the policy file's all turns it off");

	WritePolicy(policy, "{\"disabled\": [], \"revoked\": [\"" + build.key + "\"]}");
	Register();
	Check(Reason("mesh_combine").find("revoked") != std::string::npos, "a revoked build key turns it off", Reason("mesh_combine"));

	std::string restampedKey;
	std::string stamplessKey;

	for (const rcx::engine::DllFingerprint& print : build.dlls)
	{
		restampedKey += (restampedKey.empty() ? "" : ";") + print.name + "@ffffffff-" + print.textHash.substr(0, 16);
		stamplessKey += (stamplessKey.empty() ? "" : ";") + print.name + "@" + print.textHash;
	}

	WritePolicy(policy, "{\"revoked\": [\"" + restampedKey + "\"]}");
	Register();
	Check(Reason("mesh_combine").find("revoked") != std::string::npos, "a revoked build stays off after a stamp-only rebuild", Reason("mesh_combine"));

	WritePolicy(policy, "{\"revoked\": [\"" + stamplessKey + "\"]}");
	Register();
	Check(Reason("mesh_combine").find("revoked") != std::string::npos, "a revocation without stamps, by full hash, turns it off", Reason("mesh_combine"));

	std::string otherCode = restampedKey;
	otherCode[otherCode.find('-') + 1] = otherCode[otherCode.find('-') + 1] == '0' ? '1' : '0';
	WritePolicy(policy, "{\"revoked\": [\"" + otherCode + "\"]}");
	Register();
	Check(Reason("mesh_combine").empty(), "a revocation of other code leaves it on", Reason("mesh_combine"));

	WritePolicy(policy, "{\"revoked\": [\"engine.dll@00000000-0000000000000000\"]}");
	Register();
	Check(Reason("mesh_combine").empty(), "another build key's revocation leaves it on", Reason("mesh_combine"));
	DeleteFileW(policy.c_str());

	Check(rcx::engine::Arm("mesh_combine"), "arms the crash latch");
	Check(GetFileAttributesW(latch.c_str()) != INVALID_FILE_ATTRIBUTES, "the latch file is written");

	std::string reason;
	Check(!rcx::engine::ClearLatch("mesh_combine", reason), "the latch can't be cleared while the feature is in use", reason);

	rcx::engine::DisarmAll();
	Check(GetFileAttributesW(latch.c_str()) == INVALID_FILE_ATTRIBUTES, "a clean close removes the latch file");

	Register();
	Check(Reason("mesh_combine").empty(), "on after a clean close");

	rcx::engine::Arm("mesh_combine");
	Register();
	Check(Reason("mesh_combine").find("clean close") != std::string::npos, "a latch left by a crash keeps it off at the next load", Reason("mesh_combine"));
	Check(Build("mesh_combine").latched, "the build reports the latch");

	rcx::engine::DisarmAll();
	WritePolicy(latch, build.key);
	Register();
	Check(!Reason("mesh_combine").empty(), "still off until the latch is cleared");
	Check(rcx::engine::ClearLatch("mesh_combine", reason), "ClearLatch removes it", reason);
	Register();
	Check(Reason("mesh_combine").empty(), "on at the load after ClearLatch", Reason("mesh_combine"));
	Check(!rcx::engine::ClearLatch("not_a_feature", reason), "ClearLatch refuses a name that isn't an engine feature");

	WritePolicy(latch, build.key);
	Register();
	Check(!Reason("mesh_combine").empty() && Build("mesh_combine").latched, "latched again for Unlatch");
	Check(rcx::engine::Unlatch("mesh_combine", reason), "Unlatch turns it back on in the same load", reason);
	Check(Reason("mesh_combine").empty(), "no disabled reason after Unlatch", Reason("mesh_combine"));
	Check(!Build("mesh_combine").latched, "the build no longer reports the latch");
	Check(GetFileAttributesW(latch.c_str()) == INVALID_FILE_ATTRIBUTES, "Unlatch removes the latch file");
	Check(rcx::engine::Unlatch("mesh_combine", reason), "Unlatch on a feature that's on and unlatched is true", reason);

	WritePolicy(latch, build.key);
	Register();
	rcx::engine::DisableForSession("mesh_combine", "turned off for this session by Lua: test");
	Check(!rcx::engine::Unlatch("mesh_combine", reason) && reason.find("by Lua") != std::string::npos, "Lua's Disable still holds after Unlatch", reason);
	Check(Reason("mesh_combine").find("by Lua") != std::string::npos, "and the reason says so", Reason("mesh_combine"));

	WritePolicy(latch, build.key);
	Register();
	WritePolicy(policy, "{\"disabled\": [\"mesh_combine\"]}");
	Check(!rcx::engine::Unlatch("mesh_combine", reason) && reason.find("policy") != std::string::npos, "a policy file written after the load is read again by Unlatch", reason);
	Check(GetFileAttributesW(latch.c_str()) == INVALID_FILE_ATTRIBUTES, "the latch file is gone even so");

	WritePolicy(latch, build.key);
	Register();
	Check(Reason("mesh_combine").find("policy") != std::string::npos, "the policy's reason comes first at load", Reason("mesh_combine"));
	Check(!rcx::engine::Unlatch("mesh_combine", reason) && reason.find("policy") != std::string::npos, "Unlatch leaves a feature the policy keeps off", reason);
	DeleteFileW(policy.c_str());

	Register();
	rcx::engine::Arm("mesh_combine");
	Check(!rcx::engine::Unlatch("mesh_combine", reason) && reason.find("in use") != std::string::npos, "Unlatch refuses while the feature is in use", reason);
	rcx::engine::DisarmAll();
	Check(!rcx::engine::Unlatch("not_a_feature", reason) && reason.find("not an engine feature") != std::string::npos, "Unlatch refuses a name that isn't an engine feature", reason);

	RemoveDirectoryW((folder + L"rcx_state").c_str());
	std::printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
