#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "storage/disk_manager.h"
#include "storage/page_header.h"

// Eviction tests: more pages than frames, so pages are written out and reloaded.
class BufferPoolEvictionTest : public ::testing::Test {
protected:
    const std::string db_name = "buffer_pool_eviction_test.db";

    void SetUp() override {
        std::remove(db_name.c_str());
        dm_ = std::make_unique<DiskManager>(db_name);
    }

    void TearDown() override {
        bpm_.reset();  // before dm_: its disk scheduler thread uses dm_
        dm_.reset();
        std::remove(db_name.c_str());
    }

    // writes num_pages pages, then reads them all back several times, so pages
    // that have aged out of the replacer's ghost lists are loaded again
    void WriteThenRereadPages(size_t num_frames, int num_pages) {
        bpm_ = std::make_unique<BufferPoolManager>(num_frames, dm_.get());
        std::vector<page_id_t> ids;
        for (int i = 0; i < num_pages; ++i) {
            ids.push_back(bpm_->NewPage());
            auto guard = bpm_->CheckedWritePage(ids.back());
            ASSERT_TRUE(guard.has_value()) << "no evictable frame for page " << i;
            std::memcpy(guard->GetDataMut() + sizeof(PageHeader), &i, sizeof(i));
        }
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < num_pages; ++i) {
                auto guard = bpm_->CheckedReadPage(ids[i]);
                ASSERT_TRUE(guard.has_value()) << "no evictable frame for page " << i;
                int value = -1;
                std::memcpy(&value, guard->GetData() + sizeof(PageHeader), sizeof(value));
                ASSERT_EQ(value, i);
            }
        }
    }

    std::unique_ptr<DiskManager> dm_;
    std::unique_ptr<BufferPoolManager> bpm_;
};

TEST_F(BufferPoolEvictionTest, SlightlyMorePagesThanFrames) { WriteThenRereadPages(5, 8); }

TEST_F(BufferPoolEvictionTest, ManyMorePagesThanFrames) { WriteThenRereadPages(16, 100); }
