// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstring>

#include "core/file_sys/fssystem/fssystem_compression_common.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys
{

class CompressedStorage;
class AesCtrCounterExtendedStorage;
class IndirectStorage;
class SparseStorage;

struct NcaCryptoConfiguration;

using KeyGenerationFunction = void (*)(void * dst_key, size_t dst_key_size, const void * src_key, size_t src_key_size, int32_t key_type);
using VerifySign1Function = bool (*)(const void * sig, size_t sig_size, const void * data, size_t data_size, uint8_t generation);

struct NcaCompressionConfiguration
{
    GetDecompressorFunction get_decompressor;
};
static_assert(std::is_trivial_v<NcaCompressionConfiguration>);

class NcaReader
{
    YUZU_NON_COPYABLE(NcaReader);
    YUZU_NON_MOVEABLE(NcaReader);

public:
    NcaReader();
    ~NcaReader();

    Result Initialize(VirtualFile base_storage, const NcaCompressionConfiguration & compression_cfg);

    VirtualFile GetSharedBodyStorage();
    uint32_t GetMagic() const;
    NcaHeader::DistributionType GetDistributionType() const;
    NcaHeader::ContentType GetContentType() const;
    uint8_t GetHeaderSign1KeyGeneration() const;
    uint8_t GetKeyGeneration() const;
    uint8_t GetKeyIndex() const;
    uint64_t GetContentSize() const;
    uint64_t GetProgramId() const;
    uint32_t GetContentIndex() const;
    uint32_t GetSdkAddonVersion() const;
    void GetRightsId(uint8_t * dst, size_t dst_size) const;
    bool HasFsInfo(int32_t index) const;
    int32_t GetFsCount() const;
    const Hash & GetFsHeaderHash(int32_t index) const;
    void GetFsHeaderHash(Hash * dst, int32_t index) const;
    void GetFsInfo(NcaHeader::FsInfo * dst, int32_t index) const;
    uint64_t GetFsOffset(int32_t index) const;
    uint64_t GetFsEndOffset(int32_t index) const;
    uint64_t GetFsSize(int32_t index) const;
    void GetEncryptedKey(void * dst, size_t size) const;
    bool IsSoftwareAesPrioritized() const;
    void PrioritizeSoftwareAes();
    bool IsAvailableSwKey() const;
    void GetRawData(void * dst, size_t dst_size) const;
    Result ReadHeader(NcaFsHeader * dst, int32_t index) const;

    GetDecompressorFunction GetDecompressor() const;

    bool GetHeaderSign1Valid() const;

    void GetHeaderSign2(void * dst, size_t size) const;

private:
    NcaHeader m_header;
    VirtualFile m_body_storage;
    VirtualFile m_header_storage;
    bool m_is_software_aes_prioritized;
    bool m_is_available_sw_key;
    bool m_is_header_sign1_signature_valid;
    GetDecompressorFunction m_get_decompressor;
};

class NcaFsHeaderReader
{
    YUZU_NON_COPYABLE(NcaFsHeaderReader);
    YUZU_NON_MOVEABLE(NcaFsHeaderReader);

public:
    NcaFsHeaderReader() :
        m_fs_index(-1)
    {
        std::memset(std::addressof(m_data), 0, sizeof(m_data));
    }

    Result Initialize(const NcaReader & reader, int32_t index);
    bool IsInitialized() const
    {
        return m_fs_index >= 0;
    }

    void GetRawData(void * dst, size_t dst_size) const;

    NcaFsHeader::HashData & GetHashData();
    const NcaFsHeader::HashData & GetHashData() const;
    uint16_t GetVersion() const;
    int32_t GetFsIndex() const;
    NcaFsHeader::FsType GetFsType() const;
    NcaFsHeader::HashType GetHashType() const;
    NcaFsHeader::EncryptionType GetEncryptionType() const;
    NcaPatchInfo & GetPatchInfo();
    const NcaPatchInfo & GetPatchInfo() const;
    const NcaAesCtrUpperIv GetAesCtrUpperIv() const;

    bool IsSkipLayerHashEncryption() const;
    Result GetHashTargetOffset(int64_t * out) const;

    bool ExistsSparseLayer() const;
    NcaSparseInfo & GetSparseInfo();
    const NcaSparseInfo & GetSparseInfo() const;

    bool ExistsCompressionLayer() const;
    NcaCompressionInfo & GetCompressionInfo();
    const NcaCompressionInfo & GetCompressionInfo() const;

    bool ExistsPatchMetaHashLayer() const;
    NcaMetaDataHashDataInfo & GetPatchMetaDataHashDataInfo();
    const NcaMetaDataHashDataInfo & GetPatchMetaDataHashDataInfo() const;
    NcaFsHeader::MetaDataHashType GetPatchMetaHashType() const;

    bool ExistsSparseMetaHashLayer() const;
    NcaMetaDataHashDataInfo & GetSparseMetaDataHashDataInfo();
    const NcaMetaDataHashDataInfo & GetSparseMetaDataHashDataInfo() const;
    NcaFsHeader::MetaDataHashType GetSparseMetaHashType() const;

private:
    NcaFsHeader m_data;
    int32_t m_fs_index;
};

class NcaFileSystemDriver
{
    YUZU_NON_COPYABLE(NcaFileSystemDriver);
    YUZU_NON_MOVEABLE(NcaFileSystemDriver);

public:
    struct StorageContext
    {
        bool open_raw_storage;
        VirtualFile body_substorage;
        std::shared_ptr<SparseStorage> current_sparse_storage;
        VirtualFile sparse_storage_meta_storage;
        std::shared_ptr<SparseStorage> original_sparse_storage;
        void * external_current_sparse_storage;
        void * external_original_sparse_storage;
        VirtualFile aes_ctr_ex_storage_meta_storage;
        VirtualFile aes_ctr_ex_storage_data_storage;
        std::shared_ptr<AesCtrCounterExtendedStorage> aes_ctr_ex_storage;
        VirtualFile indirect_storage_meta_storage;
        std::shared_ptr<IndirectStorage> indirect_storage;
        VirtualFile fs_data_storage;
        VirtualFile compressed_storage_meta_storage;
        std::shared_ptr<CompressedStorage> compressed_storage;

        VirtualFile patch_layer_info_storage;
        VirtualFile sparse_layer_info_storage;

        VirtualFile external_original_storage;
    };

private:
    enum class AlignmentStorageRequirement
    {
        CacheBlockSize = 0,
        None = 1,
    };

public:
    NcaFileSystemDriver(std::shared_ptr<NcaReader> reader) :
        m_original_reader(),
        m_reader(reader)
    {
        ASSERT(m_reader != nullptr);
    }

    NcaFileSystemDriver(std::shared_ptr<NcaReader> original_reader, std::shared_ptr<NcaReader> reader) :
        m_original_reader(original_reader),
        m_reader(reader)
    {
        ASSERT(m_reader != nullptr);
    }

    Result OpenStorageWithContext(VirtualFile * out, NcaFsHeaderReader * out_header_reader, int32_t fs_index, StorageContext * ctx);

    Result OpenStorage(VirtualFile * out, NcaFsHeaderReader * out_header_reader, int32_t fs_index)
    {
        // Create a storage context.
        StorageContext ctx{};

        // Open the storage.
        R_RETURN(OpenStorageWithContext(out, out_header_reader, fs_index, std::addressof(ctx)));
    }

public:
    Result CreateStorageByRawStorage(VirtualFile * out, const NcaFsHeaderReader * header_reader, VirtualFile raw_storage, StorageContext * ctx);

private:
    Result OpenStorageImpl(VirtualFile * out, NcaFsHeaderReader * out_header_reader, int32_t fs_index, StorageContext * ctx);
    Result OpenIndirectableStorageAsOriginal(VirtualFile * out, const NcaFsHeaderReader * header_reader, StorageContext * ctx);
    Result CreateBodySubStorage(VirtualFile * out, int64_t offset, int64_t size);
    Result CreateSparseStorageMetaStorage(VirtualFile * out, VirtualFile base_storage, int64_t offset, const NcaAesCtrUpperIv & upper_iv, const NcaSparseInfo & sparse_info);
    Result CreateSparseStorageCore(std::shared_ptr<SparseStorage> * out, VirtualFile base_storage, int64_t base_size, VirtualFile meta_storage, const NcaSparseInfo & sparse_info, bool external_info);
    Result CreateSparseStorage(VirtualFile * out, int64_t * out_fs_data_offset, std::shared_ptr<SparseStorage> * out_sparse_storage, VirtualFile * out_meta_storage, int32_t index, const NcaAesCtrUpperIv & upper_iv, const NcaSparseInfo & sparse_info);
    Result CreateSparseStorageMetaStorageWithVerification(VirtualFile * out, VirtualFile * out_verification, VirtualFile base_storage, int64_t offset, const NcaAesCtrUpperIv & upper_iv, const NcaSparseInfo & sparse_info, const NcaMetaDataHashDataInfo & meta_data_hash_data_info);
    Result CreateSparseStorageWithVerification(VirtualFile * out, int64_t * out_fs_data_offset, std::shared_ptr<SparseStorage> * out_sparse_storage, VirtualFile * out_meta_storage, VirtualFile * out_verification, int32_t index, const NcaAesCtrUpperIv & upper_iv, const NcaSparseInfo & sparse_info, const NcaMetaDataHashDataInfo & meta_data_hash_data_info, NcaFsHeader::MetaDataHashType meta_data_hash_type);
    Result CreateAesCtrExStorageMetaStorage(VirtualFile * out, VirtualFile base_storage, int64_t offset, NcaFsHeader::EncryptionType encryption_type, const NcaAesCtrUpperIv & upper_iv, const NcaPatchInfo & patch_info);
    Result CreateAesCtrExStorage(VirtualFile * out, std::shared_ptr<AesCtrCounterExtendedStorage> * out_ext, VirtualFile base_storage, VirtualFile meta_storage, int64_t counter_offset, const NcaAesCtrUpperIv & upper_iv, const NcaPatchInfo & patch_info);
    Result CreateIndirectStorageMetaStorage(VirtualFile * out, VirtualFile base_storage, const NcaPatchInfo & patch_info);
    Result CreateIndirectStorage(VirtualFile * out, std::shared_ptr<IndirectStorage> * out_ind, VirtualFile base_storage, VirtualFile original_data_storage, VirtualFile meta_storage, const NcaPatchInfo & patch_info);
    Result CreatePatchMetaStorage(VirtualFile * out_aes_ctr_ex_meta, VirtualFile * out_indirect_meta, VirtualFile * out_verification, VirtualFile base_storage, int64_t offset, const NcaAesCtrUpperIv & upper_iv, const NcaPatchInfo & patch_info, const NcaMetaDataHashDataInfo & meta_data_hash_data_info);
    Result CreateSha256Storage(VirtualFile * out, VirtualFile base_storage, const NcaFsHeader::HashData::HierarchicalSha256Data & sha256_data);
    Result CreateIntegrityVerificationStorage(VirtualFile * out, VirtualFile base_storage, const NcaFsHeader::HashData::IntegrityMetaInfo & meta_info);
    Result CreateIntegrityVerificationStorageForMeta(VirtualFile * out, VirtualFile * out_verification, VirtualFile base_storage, int64_t offset, const NcaMetaDataHashDataInfo & meta_data_hash_data_info);
    Result CreateIntegrityVerificationStorageImpl(VirtualFile * out, VirtualFile base_storage, const NcaFsHeader::HashData::IntegrityMetaInfo & meta_info, int64_t layer_info_offset, int max_data_cache_entries, int max_hash_cache_entries, int8_t buffer_level);
    Result CreateRegionSwitchStorage(VirtualFile * out, const NcaFsHeaderReader * header_reader, VirtualFile inside_storage, VirtualFile outside_storage);
    Result CreateCompressedStorage(VirtualFile * out, std::shared_ptr<CompressedStorage> * out_cmp, VirtualFile * out_meta, VirtualFile base_storage, const NcaCompressionInfo & compression_info);

public:
    Result CreateCompressedStorage(VirtualFile * out, std::shared_ptr<CompressedStorage> * out_cmp, VirtualFile * out_meta, VirtualFile base_storage, const NcaCompressionInfo & compression_info, GetDecompressorFunction get_decompressor);

private:
    std::shared_ptr<NcaReader> m_original_reader;
    std::shared_ptr<NcaReader> m_reader;
};

} // namespace FileSys
