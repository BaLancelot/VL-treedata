#include "disk_manager.h"
#include "write_ahead_log.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

DiskManager::DiskManager(std::filesystem::path file, IOHook hook, bool use_wal)
  : io_hook_(std::move(hook)), db_file_path_(file), db_file_(file,
                                  std::ios::in |
                                  std::ios::out |
                                  std::ios::binary) {
  // validate file opened
  if (!db_file_) {
    throw std::runtime_error("Unable to open database file: " + 
        db_file_path_.string());
  }
  if (use_wal) wal_ = std::make_unique<WriteAheadLog>(file, io_hook_);
}

DiskManager::~DiskManager() = default;

void DiskManager::Commit() {
  RequireHealthy();
  try { if (wal_) wal_->Commit(); }
  catch (...) { failed_ = true; throw; }
}

void DiskManager::RestoreMetadataState(const std::vector<PageID>& reusable_page_ids,
                                       PageID next_page_id) {
  RequireHealthy();
  reusable_page_ids_ = reusable_page_ids;
  next_page_id_ = next_page_id;
  metadata_initialized_ = true;
}

PageID DiskManager::GetNextPageID() const {
  return next_page_id_;
}

const std::vector<PageID>& DiskManager::GetReusablePageIDs() const{
  return reusable_page_ids_;
}

void DiskManager::WritePage(const Page& page) {
  RequireHealthy();
  if (!metadata_initialized_) {
    throw std::runtime_error(
        "Write not allowed until DiskManager is properly initialized.");
  }

  std::streamoff offset = static_cast<std::streamoff>(
      page.GetPageID()) * PAGE_SIZE;
  
  // Set position of WRITE pointer
  BeforeIO(IOOperation::Write);
  try { if (wal_) wal_->BeforeWrite(page.GetPageID()); }
  catch (...) { failed_ = true; throw; }
  db_file_.seekp(offset);

  if (!db_file_) {
    failed_ = true;
    throw std::runtime_error("Failed to navigate database file.");
  }

  db_file_.write(reinterpret_cast<const char*>(page.GetData()), PAGE_SIZE);

  if (!db_file_) {
    failed_ = true;
    throw std::runtime_error("Failed to write to database file.");
  }
  ++stats_.page_writes;
}

Page DiskManager::ReadPage(PageID page_id) {
  RequireHealthy();
  if (!metadata_initialized_ && page_id > 0) {
    throw std::runtime_error(
        "Reading outside of PageID 0 is not allowed" 
        " until DiskManager is properly initialized.");
  }

  if (page_id >= next_page_id_ ||
      std::find(reusable_page_ids_.begin(), reusable_page_ids_.end(), page_id) !=
          reusable_page_ids_.end()) {
    throw std::runtime_error("Cannot read from non-allocated / deleted page.");
  }

  Page read_res(page_id);
  std::streamoff offset = static_cast<std::streamoff>(page_id) * PAGE_SIZE;

  // Set position of READ pointer
  BeforeIO(IOOperation::Read);
  db_file_.seekg(offset);

  if (!db_file_) {
    failed_ = true;
    throw std::runtime_error("Failed to navigate database file.");
  }

  db_file_.read(reinterpret_cast<char*>(read_res.GetData()), PAGE_SIZE);

  if (db_file_.gcount() != static_cast<std::streamsize>(PAGE_SIZE)) {
    failed_ = true;
    throw std::runtime_error("Failed to read complete database page.");
  }

  if (db_file_.bad()) {
    failed_ = true;
    throw std::runtime_error("I/O error while reading database file.");
  }

  ++stats_.page_reads;
  return read_res;
}

void DiskManager::DeletePage(PageID page_id) {
  RequireHealthy();
  if (page_id == 0 || page_id >= next_page_id_) {
    throw std::runtime_error("Invalid PageID");
  }

  if (!metadata_initialized_) {
    throw std::runtime_error(
        "Delete is not allowed until DiskManager is properly initialized.");
  }

  if (std::find(reusable_page_ids_.begin(),
                reusable_page_ids_.end(),
                page_id) != reusable_page_ids_.end()) {
    throw std::runtime_error("Cannot delete already deleted page.");
  }
  reusable_page_ids_.push_back(page_id);
}


PageID DiskManager::AllocatePageID(bool reuse_deleted) {
  RequireHealthy();
  if (!metadata_initialized_) {
    throw std::runtime_error(
        "AllocatePageID is not allowed until DiskManager is properly initialized.");
  }
  PageID result;

  if (!reuse_deleted || reusable_page_ids_.empty()) {
    if (next_page_id_ == INVALID_PAGE_ID) {
      throw std::runtime_error("Page ID space exhausted.");
    }
    result = next_page_id_;
    next_page_id_++;

    return result;
  }

  result = reusable_page_ids_.back();
  reusable_page_ids_.pop_back();

  return result;
}

void DiskManager::Flush() {
  BeforeIO(IOOperation::Flush);
  db_file_.flush();
  if (!db_file_) {
    failed_ = true;
    throw std::runtime_error("Failed to flush database file.");
  }
  ++stats_.flushes;
}

void DiskManager::RequireHealthy() const {
  if (failed_) throw std::runtime_error("DiskManager failed; release it without further I/O.");
}

void DiskManager::BeforeIO(IOOperation operation) {
  RequireHealthy();
  try {
    if (io_hook_) io_hook_(operation);
  } catch (...) {
    failed_ = true;
    throw;
  }
}

Page DiskManager::AllocatePage() {
  RequireHealthy();
  if (!metadata_initialized_ ||
      (reusable_page_ids_.empty() && next_page_id_ >= INVALID_PAGE_ID - 1)) {
    throw std::runtime_error("Allocator unavailable or exhausted.");
  }
  Page page(reusable_page_ids_.empty() ? next_page_id_ : reusable_page_ids_.back());
  WritePage(page);
  AllocatePageID();  // Non-allocating commit after successful initialization.
  return page;
}
