#include "buffer_pool.h"

#include <stdexcept>

BufferPool::BufferPool(size_t pool_size, DiskManager& disk_manager, bool flush_on_destroy)
  : flush_on_destroy_(flush_on_destroy), pool_size_(pool_size), disk_manager_(disk_manager), lru_(pool_size) {

  if (pool_size_ < 1 || pool_size_ > UINT16_MAX) {
    throw std::runtime_error("Invalid pool size.");
  }
  pages_ = std::make_unique<Page[]>(pool_size_);

  // All frames are free initially
  for (size_t i = 0; i < pool_size_; i++) {
    free_frames_.push_back(static_cast<FrameID>(i));
  }
}

BufferPool::~BufferPool() noexcept {
  try {
    if (flush_on_destroy_ && !disk_manager_.HasFailed()) FlushAllPages();
  } catch (...) {
    // Explicit flushing is required to observe errors.
  }
}

Page* BufferPool::FetchPage(PageID page_id) {
  disk_manager_.RequireHealthy();
  auto resident = page_pool_.find(page_id);
  if (resident != page_pool_.end()) {
    Page* page = &pages_[resident->second];
    if (page->pin_count_ == UINT16_MAX) {
      throw std::runtime_error("Page pin count exhausted.");
    }
    ++stats_.hits;
    ++page->pin_count_;
    lru_.Pin(resident->second);
    return page;
  }

  // Select without removing the frame. All throwing work precedes the commit.
  FrameID frame = INVALID_FRAME_ID;
  const bool free = !free_frames_.empty();
  if (free) frame = free_frames_.front();
  else if (!lru_.Peek(&frame)) return nullptr;

  Page incoming = disk_manager_.ReadPage(page_id);
  Page& victim = pages_[frame];
  if (!free && victim.IsDirty()) disk_manager_.WritePage(victim);
  page_pool_.emplace(page_id, frame);
  if (free) free_frames_.pop_front();
  else {
    ++stats_.evictions;
    page_pool_.erase(victim.GetPageID());
    lru_.Pin(frame);
  }
  victim = incoming;
  victim.pin_count_ = 1;
  victim.is_dirty_ = false;
  ++stats_.misses;
  return &victim;
}

bool BufferPool::FlushPage(PageID page_id) {
  disk_manager_.RequireHealthy();
  if (page_id == INVALID_PAGE_ID || page_pool_.find(page_id) == page_pool_.end()) {
    return false;
  }

  FrameID frame_id = page_pool_[page_id];
  Page *page = &pages_[frame_id];

  disk_manager_.WritePage(*page);
  page->is_dirty_ = false;

  return true;
}

Page* BufferPool::NewPage(PageID* page_id) {
  disk_manager_.RequireHealthy();
  if (!page_id) throw std::invalid_argument("Page ID output is null.");
  FrameID frame = INVALID_FRAME_ID;
  const bool free = !free_frames_.empty();
  if (free) frame = free_frames_.front();
  else if (!lru_.Peek(&frame)) return nullptr;

  Page& victim = pages_[frame];
  if (!free && victim.IsDirty()) disk_manager_.WritePage(victim);
  // Reserve the map node before consuming a persistent ID.
  auto entry = page_pool_.emplace(INVALID_PAGE_ID, frame).first;
  Page incoming;
  try {
    incoming = disk_manager_.AllocatePage();
  } catch (...) {
    page_pool_.erase(entry);
    throw;
  }
  auto node = page_pool_.extract(entry);
  node.key() = incoming.GetPageID();
  page_pool_.insert(std::move(node));
  if (free) free_frames_.pop_front();
  else {
    ++stats_.evictions;
    page_pool_.erase(victim.GetPageID());
    lru_.Pin(frame);
  }
  victim = incoming;
  victim.pin_count_ = 1;
  victim.is_dirty_ = true;
  *page_id = incoming.GetPageID();
  return &victim;
}

bool BufferPool::DeletePage(PageID page_id) {
  disk_manager_.RequireHealthy();
  if (page_id == 0 || page_id >= disk_manager_.GetNextPageID()) {
    throw std::runtime_error("Invalid PageID.");
  }

  if (page_pool_.find(page_id) == page_pool_.end()) {
    disk_manager_.DeletePage(page_id);  // no buffer cleanup is nessecary
    return true;
  }

  FrameID frame_id = page_pool_[page_id];
  Page* page = &pages_[frame_id];

  // Can't delete page that is in use
  if (page->pin_count_ > 0) {
    return false;
  }

  free_frames_.push_back(frame_id);
  try {
    disk_manager_.DeletePage(page_id);
  } catch (...) {
    free_frames_.pop_back();
    throw;
  }

  lru_.Pin(frame_id);  // Same as erasing from LRU
  page_pool_.erase(page_id);

  page->is_dirty_ = false;
  page->page_id_ = INVALID_PAGE_ID;
  page->pin_count_ = 0;

  return true;
}

void BufferPool::FlushAllPages() {
  disk_manager_.RequireHealthy();
  for (const auto &pair : page_pool_) {
    FrameID frame_id = pair.second;
    Page *page = &pages_[frame_id];

    if (page->is_dirty_) {
      disk_manager_.WritePage(*page);
      page->is_dirty_ = false;
    }
  }
}

bool BufferPool::UnpinPage(PageID page_id, bool dirty) {
  if (page_pool_.find(page_id) == page_pool_.end()) {
    return false;
  }

  FrameID frame_id = page_pool_[page_id];
  Page* page = &pages_[frame_id];

  // Can't unpin not pinned page
  if (page->pin_count_ <= 0) {
    return false;
  }

  // Update dirty flag
  if (dirty) {
    page->is_dirty_ = true;
  }

  if (page->pin_count_ == 1) lru_.Unpin(frame_id);
  page->pin_count_--;

  return true;
}
