// Exercise the production registration helpers under redirected registry roots.
#include "../demuxer/LAVSplitter/dllmain.cpp"
#include <cstdio>
#include <stdexcept>
static void check(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}
struct RegistrySandbox
{
    std::wstring path;
    HKEY root = nullptr, classes = nullptr, machine = nullptr;
    void cleanup()
    {
        RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
        if (classes)
        {
            RegCloseKey(classes);
            classes = nullptr;
        }
        if (machine)
        {
            RegCloseKey(machine);
            machine = nullptr;
        }
        if (root)
        {
            RegCloseKey(root);
            root = nullptr;
        }
        if (!path.empty())
            RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
    }
    RegistrySandbox()
    {
        try
        {
            path = L"Software\\ARIBSplitterTests\\" + std::to_wstring(GetCurrentProcessId());
            check(RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root,
                                  nullptr) == 0,
                  "sandbox root");
            check(RegCreateKeyExW(root, L"Classes", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &classes, nullptr) == 0,
                  "classes root");
            check(RegCreateKeyExW(root, L"Machine", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr) == 0,
                  "machine root");
            check(RegOverridePredefKey(HKEY_CLASSES_ROOT, classes) == 0, "redirect HKCR");
            check(RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine) == 0, "redirect HKLM");
        }
        catch (...)
        {
            cleanup();
            throw;
        }
    }
    ~RegistrySandbox() { cleanup(); }
};
static void set(const std::wstring &path, const wchar_t *name, const std::wstring &value)
{
    HKEY key;
    check(RegCreateKeyExW(HKEY_CLASSES_ROOT, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) == 0,
          "create test mapping");
    LONG r = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
                            DWORD((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    check(r == 0, "set test mapping");
}
static std::wstring get(const std::wstring &path, const wchar_t *name)
{
    wchar_t value[1024] = {};
    DWORD bytes = sizeof(value);
    check(RegGetValueW(HKEY_CLASSES_ROOT, path.c_str(), name, RRF_RT_REG_SZ, nullptr, value, &bytes) == 0,
          "read test mapping");
    return value;
}
int main()
{
    try
    {
        RegistrySandbox sandbox;
        const std::wstring oldClsid = L"{00000000-0000-0000-0000-000000000001}";
        const std::wstring newOwner = L"{00000000-0000-0000-0000-000000000002}";
        for (auto ext : {L".ts", L".m2ts", L".mts"})
        {
            set(GetExtensionKeyPath(ext), L"Source Filter", oldClsid);
            set(GetExtensionKeyPath(ext), L"Subtype", L"original subtype");
        }
        auto streamPath = GetStreamSubtypeKeyPath(MEDIASUBTYPE_MPEG2_TRANSPORT);
        set(streamPath, L"Source Filter", oldClsid);
        set(streamPath, L"0", L"original signature");
        check(SUCCEEDED(RegisterTsSourceFilters()), "register");
        check(SUCCEEDED(RegisterTsSourceFilters()), "repeat registration");
        check(get(GetExtensionKeyPath(L".ts"), L"Subtype") == L"original subtype", "registration preserves metadata");
        for (auto ext : kTsExtensions)
            check(get(GetExtensionKeyPath(ext), L"Source Filter") == GetClsidString(__uuidof(CLAVSplitterSource)),
                  "new mapping");
        set(GetExtensionKeyPath(L".mts"), L"Source Filter", newOwner);
        UnregisterTsSourceFilters();
        for (auto ext : {L".ts", L".m2ts"})
        {
            check(get(GetExtensionKeyPath(ext), L"Source Filter") == oldClsid, "restore original owner");
            check(get(GetExtensionKeyPath(ext), L"Subtype") == L"original subtype", "restore original metadata");
        }
        check(get(GetExtensionKeyPath(L".mts"), L"Source Filter") == newOwner, "preserve subsequent owner");
        HKEY missing = nullptr;
        check(RegOpenKeyExW(HKEY_CLASSES_ROOT, GetExtensionKeyPath(L".m2t").c_str(), 0, KEY_READ, &missing) ==
                  ERROR_FILE_NOT_FOUND,
              "remove originally absent mapping");
        check(get(streamPath, L"Source Filter") == oldClsid, "restore stream owner");
        check(get(streamPath, L"0") == L"original signature", "restore stream signature");
        check(SUCCEEDED(RegisterTsSourceFilters()), "reinstall after subsequent owner");
        UnregisterTsSourceFilters();
        check(get(GetExtensionKeyPath(L".mts"), L"Source Filter") == newOwner, "reinstall restores most recent owner");

        check(SUCCEEDED(RegisterTsSourceFilters()), "register for value ownership tests");
        set(GetExtensionKeyPath(L".ts"), L"AddedByOtherApp", L"keep string");
        set(GetExtensionKeyPath(L".ts"), L"Subtype", L"updated subtype");
        set(GetExtensionKeyPath(L".m2t"), L"AddedByOtherApp", L"keep new key");
        set(GetExtensionKeyPath(L".m2t") + L"\\OtherApp", L"Setting", L"keep subkey");
        set(streamPath, L"1", L"updated signature");
        set(streamPath, L"3", L"additional signature");
        UnregisterTsSourceFilters();
        check(get(GetExtensionKeyPath(L".ts"), L"AddedByOtherApp") == L"keep string", "preserve new metadata");
        check(get(GetExtensionKeyPath(L".ts"), L"Subtype") == L"updated subtype", "preserve updated metadata");
        check(get(GetExtensionKeyPath(L".m2t"), L"AddedByOtherApp") == L"keep new key", "preserve new key metadata");
        check(get(GetExtensionKeyPath(L".m2t") + L"\\OtherApp", L"Setting") == L"keep subkey", "preserve new subkeys");
        check(get(streamPath, L"0") == L"original signature", "restore only unchanged owned signatures");
        check(get(streamPath, L"1") == L"updated signature", "preserve replaced signature");
        check(get(streamPath, L"3") == L"additional signature", "preserve additional signature");

        check(SUCCEEDED(RegisterTsSourceFilters()), "register before owner switches without uninstall");
        set(GetExtensionKeyPath(L".ts"), L"Source Filter", newOwner);
        check(SUCCEEDED(RegisterTsSourceFilters()), "register again after owner switches");
        UnregisterTsSourceFilters();
        check(get(GetExtensionKeyPath(L".ts"), L"Source Filter") == newOwner, "refresh stale backup at registration");

        // Simulate an older build which deleted extension metadata when registering.
        const auto legacyPath = GetExtensionKeyPath(L".legacy-test");
        set(legacyPath, L"Source Filter", oldClsid);
        set(legacyPath, L"Subtype", L"legacy subtype");
        BackupRegistryKey(legacyPath.c_str(), L"legacy-test");
        HKEY backup = nullptr;
        const std::wstring backupPath = std::wstring(kRegistryBackupRoot) + L"\\legacy-test";
        check(RegOpenKeyExW(HKEY_LOCAL_MACHINE, backupPath.c_str(), 0, KEY_SET_VALUE, &backup) == 0, "open legacy backup");
        RegDeleteValueW(backup, kValueBackupVersion);
        RegCloseKey(backup);
        RegDeleteTreeW(HKEY_CLASSES_ROOT, legacyPath.c_str());
        set(legacyPath, L"Source Filter", GetClsidString(__uuidof(CLAVSplitterSource)));
        RestoreRegistryKey(legacyPath.c_str(), L"legacy-test", GetClsidString(__uuidof(CLAVSplitterSource)));
        check(get(legacyPath, L"Subtype") == L"legacy subtype", "recover metadata deleted by older registration");
        puts("PASS: original mappings, repeat install, absent key, subsequent owner, stream mapping");
        puts("PASS: reinstall, per-value ownership, new metadata/subkeys and legacy backups");
        return 0;
    }
    catch (const std::exception &e)
    {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
