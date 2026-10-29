#include "record/record_page.h"

#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <vector>

int main() {
  Page page;
  RecordPage records(page);
  records.Initialize();

  const std::vector<std::byte> first{std::byte{1}, std::byte{2}};
  const std::vector<std::byte> second{
      std::byte{3}, std::byte{4}, std::byte{5}};

  auto first_slot = records.Insert(first);
  auto second_slot = records.Insert(second);

  if (records.GetRecordData(first_slot) != first ||
      records.GetRecordData(second_slot) != second) {
    std::cerr << "Inserted records did not round-trip\n";
    return 1;
  }

  records.Delete(first_slot);

  if (records.GetLiveRecordCount() != 1 ||
      records.GetRecordData(second_slot) != second) {
    std::cerr << "Deletion corrupted the remaining record\n";
    return 1;
  }

  // Reuse the deleted slot without growing the slot directory.
  auto reused_slot = records.Insert(first);
  if (reused_slot != first_slot || records.GetSlotCount() != 2 ||
      records.GetLiveRecordCount() != 2 ||
      records.GetRecordData(reused_slot) != first ||
      records.GetRecordData(second_slot) != second) {
    std::cerr << "Slot reuse corrupted records or grew the slot directory\n";
    return 1;
  }

  // Use a fresh page so the middle record has neighbors on both sides.
  Page update_page;
  RecordPage updates(update_page);
  updates.Initialize();
  auto left_slot = updates.Insert(first);
  auto middle_slot = updates.Insert(second);
  const std::vector<std::byte> third{
      std::byte{6}, std::byte{7}, std::byte{8}, std::byte{9}};
  auto right_slot = updates.Insert(third);
  const auto initial_fit = updates.GetMaximumRecordSizeFit();

  const std::vector<std::byte> grown{
      std::byte{10}, std::byte{11}, std::byte{12},
      std::byte{13}, std::byte{14}, std::byte{15}};
  updates.Update(middle_slot, grown);
  if (updates.GetRecordData(left_slot) != first ||
      updates.GetRecordData(middle_slot) != grown ||
      updates.GetRecordData(right_slot) != third ||
      updates.GetLiveRecordCount() != 3 || updates.GetSlotCount() != 3 ||
      updates.GetMaximumRecordSizeFit() !=
          initial_fit - (grown.size() - second.size())) {
    std::cerr << "Growing the middle record corrupted data or free space\n";
    return 1;
  }

  const std::vector<std::byte> shrunk{std::byte{16}};
  updates.Update(middle_slot, shrunk);
  if (updates.GetRecordData(left_slot) != first ||
      updates.GetRecordData(middle_slot) != shrunk ||
      updates.GetRecordData(right_slot) != third ||
      updates.GetLiveRecordCount() != 3 || updates.GetSlotCount() != 3 ||
      updates.GetMaximumRecordSizeFit() !=
          initial_fit + (second.size() - shrunk.size())) {
    std::cerr << "Shrinking the middle record corrupted data or free space\n";
    return 1;
  }

  // A rejected update must leave both data and metadata unchanged.
  const std::vector<std::byte> before_rejection(
      update_page.GetData(), update_page.GetData() + PAGE_SIZE);
  bool rejected = false;
  try {
    updates.Update(middle_slot,
                   std::vector<std::byte>(PAGE_SIZE, std::byte{17}));
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  const std::vector<std::byte> after_rejection(
      update_page.GetData(), update_page.GetData() + PAGE_SIZE);
  if (!rejected || before_rejection != after_rejection ||
      updates.GetRecordData(left_slot) != first ||
      updates.GetRecordData(middle_slot) != shrunk ||
      updates.GetRecordData(right_slot) != third) {
    std::cerr << "Oversized update was accepted or changed the page\n";
    return 1;
  }

  return 0;
}
