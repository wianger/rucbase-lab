/* 缓冲池在磁盘写入失败时的行为 */
#include <unistd.h>

#include "gtest/gtest.h"
#include "storage/buffer_pool_manager.h"

TEST(BufferPoolExtraTest, WriteBackFailure) {
    DiskManager disk_manager;
    int fds[2];
    const char* names[] = {"extra_a", "extra_b"};
    for (int i = 0; i < 2; i++) {
        unlink(names[i]);
        disk_manager.create_file(names[i]);
        fds[i] = disk_manager.open_file(names[i]);
    }
    BufferPoolManager bpm(1, &disk_manager);
    PageId dirty{fds[0], INVALID_PAGE_ID};
    strcpy(bpm.new_page(&dirty)->get_data(), "dirty");
    bpm.unpin_page(dirty, true);

    const int backup = dup(fds[0]);
    close(fds[0]);  // 使脏页无法写回
    PageId other{fds[1], INVALID_PAGE_ID};
    EXPECT_THROW(bpm.new_page(&other), InternalError);
    ASSERT_EQ(dup2(backup, fds[0]), fds[0]);
    close(backup);

    // 帧没有丢失，页号没有被浪费，脏页的内容也没有丢失
    ASSERT_NE(bpm.new_page(&other), nullptr);
    EXPECT_EQ(other.page_no, 0);
    bpm.unpin_page(other, true);
    Page* page = bpm.fetch_page(dirty);
    ASSERT_NE(page, nullptr);
    EXPECT_STREQ(page->get_data(), "dirty");
}
