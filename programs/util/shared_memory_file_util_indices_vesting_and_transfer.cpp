#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/detail/state/withdraw_vesting_route_object_multiindex.hpp>
#include <hive/chain/detail/state/escrow_object_multiindex.hpp>
#include <hive/chain/detail/state/savings_withdraw_object_multiindex.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_vesting_and_transfer_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::withdraw_vesting_route_index>(db, read_types));
    save(add_index_to_db<hive::chain::escrow_index>(db, read_types));
    save(add_index_to_db<hive::chain::savings_withdraw_index>(db, read_types));
    save(add_index_to_db<hive::chain::decline_voting_rights_request_index>(db, read_types));
    save(add_index_to_db<hive::chain::reward_fund_index>(db, read_types));
    save(add_index_to_db<hive::chain::recurrent_transfer_index>(db, read_types));
  }
}
