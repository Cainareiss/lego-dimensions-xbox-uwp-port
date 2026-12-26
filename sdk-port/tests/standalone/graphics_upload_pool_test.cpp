// Exercises the real pool with CPU-backed pages, without a GPU or runtime DLL.
/* Run from the SDK root:
c++ -std=c++23 -Iinclude tests/standalone/graphics_upload_pool_test.cpp \
    src/ui/graphics_upload_buffer_pool.cpp -o /tmp/graphics_upload_pool_test
*/

#include <rex/ui/graphics_upload_buffer_pool.h>

#include <cstdio>
#include <cstdlib>

namespace {

void Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

class TestPool final : public rex::ui::GraphicsUploadBufferPool {
 public:
  TestPool() : GraphicsUploadBufferPool(16) {}

  struct Allocation {
    const void* page;
    size_t offset;
  };

  Allocation Allocate(uint64_t submission, size_t size) {
    size_t offset = 0;
    Page* page = Request(submission, size, 1, offset);
    Check(page != nullptr, "page allocation succeeded");
    return {page, offset};
  }

  static inline unsigned live_pages = 0;

 private:
  struct TestPage final : Page {
    TestPage() { ++live_pages; }
    ~TestPage() override { --live_pages; }
  };

  Page* CreatePageImplementation() override { return new TestPage; }
};

void CheckTimelineWithReclaimedPages() {
  TestPool pool;
  auto first = pool.Allocate(10, 16);
  auto second = pool.Allocate(10, 8);
  Check(first.page != second.page, "the second allocation needs a new page");
  pool.Reclaim(10);
  // Both pages are writable, with no submitted pages. The active page still
  // contains eight bytes, and the first page is waiting behind it for reuse.
  pool.ChangeSubmissionTimeline();
  auto active = pool.Allocate(1, 8);
  Check(active.page == second.page && active.offset == 8,
        "changing timeline preserves the active page and write offset");
  active = pool.Allocate(1, 8);
  Check(active.page == first.page && active.offset == 0,
        "the old reclaimed page is reused after the active one fills");
  // The second page was used by submission 1. Reclaiming an older fence must
  // leave both it and the current page untouched.
  pool.Reclaim(0);
  auto same = pool.Allocate(2, 4);
  Check(same.page == active.page && same.offset == 8,
        "an incomplete fence cannot replace the active page");
  // Submission 1 completes, but the current page is still in use by 2. Only
  // append the completed second page; never replace the current page with it.
  pool.Reclaim(1);
  same = pool.Allocate(2, 4);
  Check(same.page == active.page && same.offset == 12,
        "reclaim must append pages without replacing the active page");
  auto recycled = pool.Allocate(3, 8);
  Check(recycled.page == second.page && recycled.offset == 0,
        "the completed page is reusable at the next page boundary");
}

void CheckEmptyAndRepeatedTimelineChanges() {
  TestPool pool;
  pool.ChangeSubmissionTimeline();
  pool.ChangeSubmissionTimeline();
  auto first = pool.Allocate(3, 8);
  pool.ChangeSubmissionTimeline();
  pool.ChangeSubmissionTimeline();
  auto second = pool.Allocate(1, 8);
  Check(first.page == second.page && second.offset == 8,
        "repeated timeline changes preserve a lone writable page");
}

void CheckSubmittedPagesAtTimelineChange() {
  TestPool pool;
  auto first = pool.Allocate(10, 16);
  auto second = pool.Allocate(11, 16);
  pool.ChangeSubmissionTimeline();
  auto third = pool.Allocate(1, 16);
  Check(third.page == first.page && third.page != second.page,
        "a completed old timeline returns submitted pages to the pool");
}

void CheckFenceProtectedReuse() {
  TestPool pool;
  auto first = pool.Allocate(10, 16);
  auto second = pool.Allocate(11, 16);
  pool.Reclaim(9);
  auto third = pool.Allocate(12, 16);
  Check(third.page != first.page && third.page != second.page,
        "uncompleted submissions cannot have their pages reused");
  pool.Reclaim(10);
  auto recycled = pool.Allocate(13, 16);
  Check(recycled.page == first.page,
        "the first page becomes reusable only after its fence completes");
}

}  // namespace

int main() {
  CheckTimelineWithReclaimedPages();
  Check(TestPool::live_pages == 0, "timeline switch leaked a page");
  CheckEmptyAndRepeatedTimelineChanges();
  Check(TestPool::live_pages == 0, "repeated timeline switches leaked a page");
  CheckSubmittedPagesAtTimelineChange();
  Check(TestPool::live_pages == 0, "submitted pages leaked on timeline change");
  CheckFenceProtectedReuse();
  Check(TestPool::live_pages == 0, "fence-protected reuse leaked a page");
  std::puts("PASS: real upload pool timeline changes and fence-protected reuse");
}
