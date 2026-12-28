namespace ae3::microvu
{
    struct MulSecondary
    {
        Ae3MicroVuRunFinalV1 run;
        Api::StoreBlock storeBlock;
    };

    static const MulSecondary& mulSecondary()
    {
        static const MulSecondary instance = [] {
            const char* const path = AE3_MUL_SECONDARY_DLL_PATH;
            std::vector<uint8_t> image(AE3_MUL_SECONDARY_DLL_BYTES + 1u);
            std::FILE* file = _wfopen(AE3_MUL_SECONDARY_DLL_WPATH, L"rb");
            if (!file)
                Api::fail("cannot open secondary MUL engine", path);
            const size_t size = std::fread(image.data(), 1, image.size(), file);
            std::fclose(file);
            if (size != AE3_MUL_SECONDARY_DLL_BYTES)
                Api::fail("secondary MUL engine size differs", path);
            image.resize(size);
            if (Api::sha256Hex(image) != AE3_MUL_SECONDARY_DLL_SHA256)
                Api::fail("secondary MUL engine SHA-256 differs", path);
            auto* module = LoadLibraryW(AE3_MUL_SECONDARY_DLL_WPATH);
            if (!module)
                Api::fail("cannot load secondary MUL engine", path);
            const auto version = reinterpret_cast<Api::AbiVersion>(GetProcAddress(module, "ae3mv_abi_version"));
            const auto finalVersion = reinterpret_cast<Api::AbiVersion>(GetProcAddress(module, "ae3mv_final_v1_version"));
            const auto initialize = reinterpret_cast<Api::Initialize>(GetProcAddress(module, "ae3mv_initialize"));
            const auto run = reinterpret_cast<Ae3MicroVuRunFinalV1>(GetProcAddress(module, "ae3mv_run_final_v1"));
            const auto storeBlock = reinterpret_cast<Api::StoreBlock>(GetProcAddress(module, "ae3mv_store_block"));
            constexpr uint32_t expectedFinal = kAe3MicroVuFinalV1 + sizeof(Ae3MicroVuBlockV1) +
                sizeof(Ae3MicroVuFinalResultV1) * 3u;
            if (!version || !finalVersion || !initialize || !run || !storeBlock ||
                version() != Api::expectedAbi() || finalVersion() != expectedFinal || !initialize(0))
                Api::fail("secondary MUL engine ABI or initialization differs", path);
            return MulSecondary{run, storeBlock};
        }();
        return instance;
    }

    // Only consulted after a primary compatibility refusal. Revalidate exact
    // code bytes on change, including after a device reset or owner change.
    static bool mulSecondarySupportsCode(const uint8_t* code, size_t size)
    {
        static thread_local std::vector<uint8_t> lastCode;
        static thread_local bool supported;
        if (lastCode.size() != size || std::memcmp(code, lastCode.data(), size) != 0)
        {
            lastCode.assign(code, code + size);
            const auto signature = Api::sha256Hex(lastCode);
            supported = signature == AE3_MUL_SECONDARY_CODE_SHA256 ||
                        signature == "26fae5a6b64f6f675739a92416e9814ba8e7b9b5b36c33defb5acf1ba2187169";
        }
        return supported;
    }
}
