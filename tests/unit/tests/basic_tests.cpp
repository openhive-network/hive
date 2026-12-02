/*
  * Copyright (c) 2020-2026 Hive blockchain community contributors.
  * Hive is a decentralized, open-source blockchain project maintained by its community.
  *
  * Copyright (c) 2015 Cryptonomex, Inc., and contributors.
  *
  * The MIT License
  *
  * Permission is hereby granted, free of charge, to any person obtaining a copy
  * of this software and associated documentation files (the "Software"), to deal
  * in the Software without restriction, including without limitation the rights
  * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  * copies of the Software, and to permit persons to whom the Software is
  * furnished to do so, subject to the following conditions:
  *
  * The above copyright notice and this permission notice shall be included in
  * all copies or substantial portions of the Software.
  *
  * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  * THE SOFTWARE.
  */

#include <boost/test/unit_test.hpp>
#include <boost/version.hpp>

#include <hive/chain/hive_fwd.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/database_authority_getter.hpp>
#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/fork_database.hpp>
#include <hive/chain/notifications.hpp>
#include <hive/chain/detail/state/account_object.hpp>
#include <hive/chain/detail/state/block_summary_object.hpp>
#include <hive/chain/detail/state/comment_object.hpp>
#include <hive/chain/detail/state/witness_objects.hpp>
#include <hive/chain/detail/state/convert_request_object.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object.hpp>
#include <hive/chain/detail/state/escrow_object.hpp>
#include <hive/chain/detail/state/savings_withdraw_object.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object.hpp>
#include <hive/chain/detail/state/feed_history_object.hpp>
#include <hive/chain/detail/state/limit_order_object.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object.hpp>
#include <hive/chain/detail/state/reward_fund_object.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object.hpp>
#include <hive/chain/detail/state/dhf_objects.hpp>
#include <hive/chain/detail/state/transaction_object.hpp>
#include <hive/chain/rc/rc_objects_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object.hpp>
#include <hive/chain/detail/state/global_property_object.hpp>
// Multiindex headers for index type definitions
#include <hive/chain/detail/state/comment_object_multiindex.hpp>
#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/detail/state/dhf_objects_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>
#include <hive/chain/detail/state/limit_order_object_multiindex.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object_multiindex.hpp>
#include <hive/chain/detail/state/convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/escrow_object_multiindex.hpp>
#include <hive/chain/detail/state/savings_withdraw_object_multiindex.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object_multiindex.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object_multiindex.hpp>

#include <hive/chain/util/reward.hpp>
#include <hive/chain/witness_schedule.hpp>
#include <hive/chain/util/balance.hpp>

#include <hive/chain/util/decoded_types_data_storage.hpp>

#include <hive/protocol/forward_keyauths.hpp>
#include <hive/protocol/hive_operations.hpp>
#include <hive/protocol/protocol.hpp>
#include <hive/protocol/transaction_util.hpp>
#include <hive/protocol/words.hpp>

#include <fc/crypto/digest.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/uint128.hpp>
#include <fc/reflect/typename.hpp>
#include <fc/static_variant.hpp>
#include <fc/optional.hpp>
#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <hive/utilities/signal.hpp>
#include <hive/utilities/tempdir.hpp>
#include "../db_fixture/clean_database_fixture.hpp"

#include <boost/scope_exit.hpp>
#include <boost/signals2/connection.hpp>
#include <boost/signals2/shared_connection_block.hpp>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <random>
#include <string>
#include <thread>

using namespace hive;
using namespace hive::chain;
using namespace hive::protocol;

namespace std
{

ostream& operator << (ostream& o, const fc::uint128_t& u)
  {
  return o << to_string(u);
  }

} // namespace std

namespace
{

struct dummy : public object< 1111, dummy >
{
  CHAINBASE_OBJECT( dummy );
};

struct __test_for_alignment
{
  char            m1;
  ::fc::uint128_t m2 = 2;
  int             m3;
  ::fc::uint128_t m4 = 4;
  char            m5;
};

}

namespace fc
{
template<> struct get_typename<__test_for_alignment> { static const char* name() { return "__test_for_alignment"; } };
}

/* Types used to check serialization descriptors. Namespace `v1` holds the reference version of `record`, the others hold its changed versions. */
namespace serialization_test
{
  template <typename Container>
  struct holder
  {
    Container items;
    uint64_t count = 0;
  };

  struct alt_a { uint8_t a = 0; };
  struct alt_b { uint16_t b = 0; };

  namespace v1
  {
    enum kind { first = 0, second = 1 };
    struct record { uint32_t id = 0; uint64_t amount = 0; kind k = first; fc::static_variant<alt_a, alt_b> payload; };
  }
  namespace added
  {
    struct record { uint32_t id = 0; uint64_t amount = 0; v1::kind k = v1::first; fc::static_variant<alt_a, alt_b> payload; uint8_t extra = 0; };
  }
  namespace removed
  {
    struct record { uint32_t id = 0; v1::kind k = v1::first; fc::static_variant<alt_a, alt_b> payload; };
  }
  namespace reordered
  {
    struct record { uint64_t amount = 0; uint32_t id = 0; v1::kind k = v1::first; fc::static_variant<alt_a, alt_b> payload; };
  }
  namespace retyped
  {
    struct record { uint32_t id = 0; uint32_t amount = 0; v1::kind k = v1::first; fc::static_variant<alt_a, alt_b> payload; };
  }
  namespace renumbered
  {
    enum kind { first = 1, second = 0 };
    struct record { uint32_t id = 0; uint64_t amount = 0; kind k = first; fc::static_variant<alt_a, alt_b> payload; };
  }
  namespace variant_reordered
  {
    struct record { uint32_t id = 0; uint64_t amount = 0; v1::kind k = v1::first; fc::static_variant<alt_b, alt_a> payload; };
  }

  /* Models of chainbase::oid differing in the width of the id. */
  namespace v1
  {
    template <typename T> class oid { uint32_t _id = 0; public: uint32_t get_value() const { return _id; } };
    struct identified { oid<identified> id; };
  }
  namespace wide_id
  {
    template <typename T> class oid { uint64_t _id = 0; public: uint64_t get_value() const { return _id; } };
    struct identified { oid<identified> id; };
  }

  /* Size of a value packed with the given leaf encoding (see canonical_names::leaf_encoding); for strings - of the longest one. */
  size_t packed_size_of_leaf_encoding(const hive::chain::util::serialized_type_data::entries_vector_t& encoding)
  {
    BOOST_REQUIRE( !encoding.empty() );
    BOOST_REQUIRE_EQUAL( encoding[0].name, "encoding" );
    const std::string& kind = encoding[0].value;

    if (kind == "bytes" || kind == "string")
    {
      BOOST_REQUIRE_EQUAL( encoding.size(), 2u );
      BOOST_REQUIRE_EQUAL( encoding[1].name, kind == "bytes" ? "size" : "max_length" );
      const size_t length = std::stoul(encoding[1].value);
      return kind == "bytes" ? length : fc::raw::pack_size(std::string(length, 'x'));
    }

    BOOST_REQUIRE_EQUAL( encoding.size(), 1u );
    static const std::map<std::string, size_t> integer_sizes{
      {"int8_t", 1}, {"uint8_t", 1}, {"int16_t", 2}, {"uint16_t", 2}, {"int32_t", 4}, {"uint32_t", 4}, {"int64_t", 8}, {"uint64_t", 8}};
    const auto integer_size = integer_sizes.find(kind);
    BOOST_REQUIRE_MESSAGE( integer_size != integer_sizes.end(), "Unknown leaf encoding: " << kind );
    return integer_size->second;
  }

  template <typename T>
  void check_leaf_encoding_matches_packed_size(const T& longest_value)
  {
    const size_t described_size = packed_size_of_leaf_encoding(hive::chain::util::canonical_names::leaf_encoding<T>::encoding());
    BOOST_CHECK_MESSAGE( fc::raw::pack_size(longest_value) == described_size,
      hive::chain::util::canonical_type_name<T>() << " is packed to " << fc::raw::pack_size(longest_value) << " bytes, but its encoding describes " << described_size );
  }

  /* Serialization descriptors of `record` from namespace `version`, presented as if they described serialization_test::v1::record. */
  template <typename Record>
  std::string serialized_data_json_as_v1(const std::string& version)
  {
    hive::chain::util::decoded_types_data_storage dtds;
    dtds.register_new_type<Record>();
    std::string json = dtds.generate_serialized_types_data_json_string();
    const std::string from = "serialization_test::" + version + "::";
    const std::string to = "serialization_test::v1::";
    for (size_t pos = json.find(from); pos != std::string::npos; pos = json.find(from, pos + to.size()))
      json.replace(pos, from.size(), to);
    return json;
  }
}

FC_REFLECT_TEMPLATE( (typename Container), serialization_test::holder<Container>, (items)(count) )
FC_REFLECT( serialization_test::alt_a, (a) )
FC_REFLECT( serialization_test::alt_b, (b) )
FC_REFLECT_ENUM( serialization_test::v1::kind, (first)(second) )
FC_REFLECT( serialization_test::v1::record, (id)(amount)(k)(payload) )
FC_REFLECT( serialization_test::added::record, (id)(amount)(k)(payload)(extra) )
FC_REFLECT( serialization_test::removed::record, (id)(k)(payload) )
FC_REFLECT( serialization_test::reordered::record, (amount)(id)(k)(payload) )
FC_REFLECT( serialization_test::retyped::record, (id)(amount)(k)(payload) )
FC_REFLECT_ENUM( serialization_test::renumbered::kind, (first)(second) )
FC_REFLECT( serialization_test::renumbered::record, (id)(amount)(k)(payload) )
FC_REFLECT( serialization_test::variant_reordered::record, (id)(amount)(k)(payload) )
FC_REFLECT( serialization_test::v1::identified, (id) )
FC_REFLECT( serialization_test::wide_id::identified, (id) )

namespace hive { namespace chain { namespace util {
  namespace canonical_names
  {
    template <typename T>
    struct leaf_encoding<serialization_test::v1::oid<T>> : object_id_encoding<serialization_test::v1::oid<T>> {};
    template <typename T>
    struct leaf_encoding<serialization_test::wide_id::oid<T>> : object_id_encoding<serialization_test::wide_id::oid<T>> {};
  }
  namespace decoders { namespace non_reflected_types
  {
    template <typename T>
    struct specific_type_decoder<serialization_test::v1::oid<T>> { void decode(decoded_types_data_storage&) const {} };
    template <typename T>
    struct specific_type_decoder<serialization_test::wide_id::oid<T>> { void decode(decoded_types_data_storage&) const {} };
  } }
} } }

BOOST_FIXTURE_TEST_SUITE( basic_tests, clean_database_fixture )

BOOST_AUTO_TEST_CASE( fixed_string_verification )
{
  using hive::protocol::details::truncation_controller;

  try
  {
    BOOST_TEST_MESSAGE( "Testing: fixed_string verification" );

    {
      account_name_type::set_verify( false );

      transfer_operation op;
      op.from = "abcde-0123456789";
      op.to = "bob";
      op.memo = "Memo";
      op.amount = asset( 100, HIVE_SYMBOL );
      op.validate();
    }

    {
      account_name_type::set_verify( false );

      transfer_operation op;
      op.from = "abcde-0123456789xxx";
      op.to = "bob";
      op.memo = "Memo";
      op.amount = asset( 100, HIVE_SYMBOL );
      op.validate();
    }

    {
      account_name_type::set_verify( true );

      transfer_operation op;
      op.from = "abcde-0123456789";
      op.to = "bob";
      op.memo = "Memo";
      op.amount = asset( 100, HIVE_SYMBOL );

      op.validate();
    }

    {
      account_name_type::set_verify( true );

      transfer_operation op;

      auto _assign = [&op]()
      {
        op.from = "abcde-0123456789xxx";
      };
      HIVE_REQUIRE_ASSERT( _assign(), "in_len <= sizeof(data)" );

      account_name_type::set_verify( false );
    }

  }
  FC_LOG_AND_RETHROW()
}


BOOST_AUTO_TEST_CASE( pow2_equihash )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing: pow2_equihash verification" );

    {
      // From block 7406607 #71af0aaf975fda4b96fcee2b6394d870d24df736
      equihash_pow pow;
      pow.input = {
        "a001",
        block_id_type{"00710409525ac2205533d5cecf688dcfb9ed9763"},
        3241876694
      };
      pow.pow_summary = 4200245725;
      pow.proof.n = 140;
      pow.proof.k = 6;
      pow.proof.seed = fc::sha256{"d296b7ce0c09a892ae175637f2f5b770a8f30bbd16e39e2c546b39751ae8a4e8"};
      pow.proof.inputs = {
        838843,1700112,591240,1271741,384555,1031240,217723,1490024,772230,1612780,939183,1884770,
        1217975,1438841,1430504,1436435,411362,1100868,307196,1390157,255802,1384698,1805320,1912373,
        280246,2028292,1272016,1803615,995155,2050443,1399714,1603127,526061,981170,566961,911924,863697,
        2026678,1045939,1730488,42567,483535,411203,1670411,1484557,1515259,1913303,2037715,840141,1323426,
        695733,1186023,998304,1599633,894176,1119032,795201,1776040,1237487,1780635,66689,585288,581870,1723459
      };

      pow.validate();
    }

    {
      // From block 7407484 #929676787fc3cec4b6cedf49d8eba7ed698e8900
      equihash_pow pow;
      pow.input = {
        "a001",
        block_id_type{"00710776cf7e8cd3680518b96ca8d0a72419c433"},
        3241876692
      };
      pow.pow_summary = 4188999104;
      pow.proof = fc::equihash::proof{};
      pow.proof.n = 140;
      pow.proof.k = 6;
      pow.proof.seed = fc::sha256{"f534ec97e3aa9e7b7c0e000b28006c410280f09531e6c4dad71430e578a39ba5"};
      pow.proof.inputs = {
        329233,1297845,501262,1685545,310896,942640,529066,1491649,750672,1843399,1636516,2073602,
        20618,1470103,1850762,1890967,439739,1085215,1421346,1454411,1069294,1125782,588750,649747,
        841815,1056734,523944,1675241,458222,1325302,90496,1449184,286656,2070435,1331022,1995358,510755,
        1602107,1560264,2014919,1218785,1593508,168293,1488584,812217,1586119,686601,1205502,1532938,1994551,
        141505,285597,323917,1059804,171026,365327,582460,1884956,940283,1125999,159195,877577,144451,698402
      };

      pow.validate();
    }

    {
      // From block 7408178 #00abb2490d30a59e12f9efb7a78148ff444b8e4b
      equihash_pow pow;
      pow.input = {
        "a001",
        block_id_type{"00710a2a6ab39bed19327eb8cf1f44a9ba24e41d"},
        3241876696
      };
      pow.pow_summary = 4164197107;
      pow.proof = fc::equihash::proof{};
      pow.proof.n = 140;
      pow.proof.k = 6;
      pow.proof.seed = fc::sha256{"baab69254bfdb3e437a6e34d09ee6dcf86dfe4ac9a2b05141472e92bab1f1e40"};
      pow.proof.inputs = {
        854372,1819335,1475713,1776662,1267268,1688857,1070270,1911823,1106615,1380250,1082723,1365538,
        768825,1594791,149109,869707,515061,1677433,66330,1259729,68009,949866,1098248,1200137,1582808,
        1953543,212114,1396150,678947,854871,14046,1995314,7541,57679,387919,1299480,1355719,2057342,
        434064,1695853,338905,1835683,210181,1757904,109690,941568,23317,1482596,1188112,1550897,305810,
        1290732,813391,1228663,1620513,2086895,544933,858155,1031678,1619061,304166,1530484,1218076,1636531
      };

      pow.validate();
    }

  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( parse_size_test )
{
  BOOST_CHECK_THROW( fc::parse_size( "" ), fc::parse_error_exception );
  BOOST_CHECK_THROW( fc::parse_size( "k" ), fc::parse_error_exception );

  BOOST_CHECK_EQUAL( fc::parse_size( "0" ), 0u );
  BOOST_CHECK_EQUAL( fc::parse_size( "1" ), 1u );
  BOOST_CHECK_EQUAL( fc::parse_size( "2" ), 2u );
  BOOST_CHECK_EQUAL( fc::parse_size( "3" ), 3u );
  BOOST_CHECK_EQUAL( fc::parse_size( "4" ), 4u );

  BOOST_CHECK_EQUAL( fc::parse_size( "9" ),   9u );
  BOOST_CHECK_EQUAL( fc::parse_size( "10" ), 10u );
  BOOST_CHECK_EQUAL( fc::parse_size( "11" ), 11u );
  BOOST_CHECK_EQUAL( fc::parse_size( "12" ), 12u );

  BOOST_CHECK_EQUAL( fc::parse_size( "314159265"), 314159265u );
  BOOST_CHECK_EQUAL( fc::parse_size( "1k" ), 1024u );
  BOOST_CHECK_THROW( fc::parse_size( "1a" ), fc::parse_error_exception );
  BOOST_CHECK_EQUAL( fc::parse_size( "1kb" ), 1000u );
  BOOST_CHECK_EQUAL( fc::parse_size( "1MiB" ), 1048576u );
  BOOST_CHECK_EQUAL( fc::parse_size( "32G" ), 34359738368u );
}

/**
  * Verify that names are RFC-1035 compliant https://tools.ietf.org/html/rfc1035
  * https://github.com/cryptonomex/graphene/issues/15
  */
BOOST_AUTO_TEST_CASE( valid_name_test )
{
  BOOST_CHECK( !is_valid_account_name( "a" ) );
  BOOST_CHECK( !is_valid_account_name( "A" ) );
  BOOST_CHECK( !is_valid_account_name( "0" ) );
  BOOST_CHECK( !is_valid_account_name( "." ) );
  BOOST_CHECK( !is_valid_account_name( "-" ) );

  BOOST_CHECK( !is_valid_account_name( "aa" ) );
  BOOST_CHECK( !is_valid_account_name( "aA" ) );
  BOOST_CHECK( !is_valid_account_name( "a0" ) );
  BOOST_CHECK( !is_valid_account_name( "a." ) );
  BOOST_CHECK( !is_valid_account_name( "a-" ) );

  BOOST_CHECK( is_valid_account_name( "aaa" ) );
  BOOST_CHECK( !is_valid_account_name( "aAa" ) );
  BOOST_CHECK( is_valid_account_name( "a0a" ) );
  BOOST_CHECK( !is_valid_account_name( "a.a" ) );
  BOOST_CHECK( is_valid_account_name( "a-a" ) );

  BOOST_CHECK( is_valid_account_name( "aa0" ) );
  BOOST_CHECK( !is_valid_account_name( "aA0" ) );
  BOOST_CHECK( is_valid_account_name( "a00" ) );
  BOOST_CHECK( !is_valid_account_name( "a.0" ) );
  BOOST_CHECK( is_valid_account_name( "a-0" ) );

  BOOST_CHECK(  is_valid_account_name( "aaa-bbb-ccc" ) );
  BOOST_CHECK(  is_valid_account_name( "aaa-bbb.ccc" ) );

  BOOST_CHECK( !is_valid_account_name( "aaa,bbb-ccc" ) );
  BOOST_CHECK( !is_valid_account_name( "aaa_bbb-ccc" ) );
  BOOST_CHECK( !is_valid_account_name( "aaa-BBB-ccc" ) );

  BOOST_CHECK( !is_valid_account_name( "1aaa-bbb" ) );
  BOOST_CHECK( !is_valid_account_name( "-aaa-bbb-ccc" ) );
  BOOST_CHECK( !is_valid_account_name( ".aaa-bbb-ccc" ) );
  BOOST_CHECK( !is_valid_account_name( "/aaa-bbb-ccc" ) );

  BOOST_CHECK( !is_valid_account_name( "aaa-bbb-ccc-" ) );
  BOOST_CHECK( !is_valid_account_name( "aaa-bbb-ccc." ) );
  BOOST_CHECK( !is_valid_account_name( "aaa-bbb-ccc.." ) );
  BOOST_CHECK( !is_valid_account_name( "aaa-bbb-ccc/" ) );

  BOOST_CHECK( !is_valid_account_name( "aaa..bbb-ccc" ) );
  BOOST_CHECK( is_valid_account_name( "aaa.bbb-ccc" ) );
  BOOST_CHECK( is_valid_account_name( "aaa.bbb.ccc" ) );

  BOOST_CHECK(  is_valid_account_name( "aaa--bbb--ccc" ) );
  BOOST_CHECK( !is_valid_account_name( "xn--san-p8a.de" ) );
  BOOST_CHECK(  is_valid_account_name( "xn--san-p8a.dex" ) );
  BOOST_CHECK( !is_valid_account_name( "xn-san-p8a.de" ) );
  BOOST_CHECK(  is_valid_account_name( "xn-san-p8a.dex" ) );

  BOOST_CHECK(  is_valid_account_name( "this-label-has" ) );
  BOOST_CHECK( !is_valid_account_name( "this-label-has-more-than-63-char.act.ers-64-to-be-really-precise" ) );
  BOOST_CHECK( !is_valid_account_name( "none.of.these.labels.has.more.than-63.chars--but.still.not.valid" ) );
}

BOOST_AUTO_TEST_CASE( merkle_root )
{
  signed_block block;
  vector<full_transaction_ptr> tx;
  vector<full_transaction_ptr> tx2;
  vector<digest_type> t;
  const uint32_t num_tx = 10;

  for( uint32_t i=0; i<num_tx; i++ )
  {
    signed_transaction _tx;
    _tx.ref_block_prefix = i;
    tx.emplace_back( hive::chain::full_transaction_type::create_from_signed_transaction( _tx, hive::protocol::pack_type::legacy, false /* cache this transaction */) );
    t.push_back( tx.back()->get_merkle_digest() );
  }

  auto c = []( const digest_type& digest ) -> checksum_type
  {   return checksum_type::hash( digest );   };

  auto d = []( const digest_type& left, const digest_type& right ) -> digest_type
  {   return digest_type::hash( std::make_pair( left, right ) );   };

  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == checksum_type() );

  tx2.push_back( tx[0] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) ==
    c(t[0])
    );

  digest_type dA, dB, dC, dD, dE, dI, dJ, dK, dM, dN, dO;

  /****************
    *              *
    *   A=d(0,1)   *
    *      / \     *
    *     0   1    *
    *              *
    ****************/

  dA = d(t[0], t[1]);

  tx2.push_back( tx[1] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dA) );

  /*************************
    *                       *
    *         I=d(A,B)      *
    *        /        \     *
    *   A=d(0,1)      B=2   *
    *      / \        /     *
    *     0   1      2      *
    *                       *
    *************************/

  dB = t[2];
  dI = d(dA, dB);

  tx2.push_back( tx[2] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dI) );

  /***************************
    *                         *
    *       I=d(A,B)          *
    *        /    \           *
    *   A=d(0,1)   B=d(2,3)   *
    *      / \    /   \       *
    *     0   1  2     3      *
    *                         *
    ***************************
    */

  dB = d(t[2], t[3]);
  dI = d(dA, dB);

  tx2.push_back( tx[3] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dI) );

  /***************************************
    *                                     *
    *                  __M=d(I,J)__       *
    *                 /            \      *
    *         I=d(A,B)              J=C   *
    *        /        \            /      *
    *   A=d(0,1)   B=d(2,3)      C=4      *
    *      / \        / \        /        *
    *     0   1      2   3      4         *
    *                                     *
    ***************************************/

  dC = t[4];
  dJ = dC;
  dM = d(dI, dJ);

  tx2.push_back( tx[4] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dM) );

  /**************************************
    *                                    *
    *                 __M=d(I,J)__       *
    *                /            \      *
    *        I=d(A,B)              J=C   *
    *       /        \            /      *
    *  A=d(0,1)   B=d(2,3)   C=d(4,5)    *
    *     / \        / \        / \      *
    *    0   1      2   3      4   5     *
    *                                    *
    **************************************/

  dC = d(t[4], t[5]);
  dJ = dC;
  dM = d(dI, dJ);

  tx2.push_back( tx[5] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dM) );

  /***********************************************
    *                                             *
    *                  __M=d(I,J)__               *
    *                 /            \              *
    *         I=d(A,B)              J=d(C,D)      *
    *        /        \            /        \     *
    *   A=d(0,1)   B=d(2,3)   C=d(4,5)      D=6   *
    *      / \        / \        / \        /     *
    *     0   1      2   3      4   5      6      *
    *                                             *
    ***********************************************/

  dD = t[6];
  dJ = d(dC, dD);
  dM = d(dI, dJ);

  tx2.push_back( tx[6] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dM) );

  /*************************************************
    *                                               *
    *                  __M=d(I,J)__                 *
    *                 /            \                *
    *         I=d(A,B)              J=d(C,D)        *
    *        /        \            /        \       *
    *   A=d(0,1)   B=d(2,3)   C=d(4,5)   D=d(6,7)   *
    *      / \        / \        / \        / \     *
    *     0   1      2   3      4   5      6   7    *
    *                                               *
    *************************************************/

  dD = d(t[6], t[7]);
  dJ = d(dC, dD);
  dM = d(dI, dJ);

  tx2.push_back( tx[7] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dM) );

  /************************************************************************
    *                                                                      *
    *                             _____________O=d(M,N)______________      *
    *                            /                                   \     *
    *                  __M=d(I,J)__                                  N=K   *
    *                 /            \                              /        *
    *         I=d(A,B)              J=d(C,D)                 K=E           *
    *        /        \            /        \            /                 *
    *   A=d(0,1)   B=d(2,3)   C=d(4,5)   D=d(6,7)      E=8                 *
    *      / \        / \        / \        / \        /                   *
    *     0   1      2   3      4   5      6   7      8                    *
    *                                                                      *
    ************************************************************************/

  dE = t[8];
  dK = dE;
  dN = dK;
  dO = d(dM, dN);

  tx2.push_back( tx[8] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dO) );

  /************************************************************************
    *                                                                      *
    *                             _____________O=d(M,N)______________      *
    *                            /                                   \     *
    *                  __M=d(I,J)__                                  N=K   *
    *                 /            \                              /        *
    *         I=d(A,B)              J=d(C,D)                 K=E           *
    *        /        \            /        \            /                 *
    *   A=d(0,1)   B=d(2,3)   C=d(4,5)   D=d(6,7)   E=d(8,9)               *
    *      / \        / \        / \        / \        / \                 *
    *     0   1      2   3      4   5      6   7      8   9                *
    *                                                                      *
    ************************************************************************/

  dE = d(t[8], t[9]);
  dK = dE;
  dN = dK;
  dO = d(dM, dN);

  tx2.push_back( tx[9] );
  BOOST_CHECK( full_block_type::compute_merkle_root( tx2 ) == c(dO) );
}

BOOST_AUTO_TEST_CASE( adjust_balance_test )
{
  ACTORS( DEFAULT_VESTING, (alice) );

  generate_block();

  BOOST_TEST_MESSAGE( "Testing adjust_balance" );
  temp_HIVE_balance hive_balance;
  temp_HBD_balance hbd_balance;
  db_plugin->debug_update( [&]( database& db)
  {
    db.modify( db.get_dynamic_global_properties(), [&]( dynamic_global_property_object& gpo )
    {
      hive_balance = gpo.issue_HIVE( HIVE_asset( 50'000 ) );
      hbd_balance = gpo.issue_HBD( HBD_asset( 100'000 ), HBD_price( 1, 1 ) );
    } );
  }, default_skip );

  BOOST_TEST_MESSAGE( " --- Testing adding HIVE_SYMBOL" );
  temp_balance any_balance( HIVE_SYMBOL );
  any_balance.transfer_from( hive_balance );
  db->adjust_balance( "alice", any_balance, asset( 50000, HIVE_SYMBOL ) );
  BOOST_REQUIRE_EQUAL( db->get_balance( "alice", HIVE_SYMBOL ), asset( 50000, HIVE_SYMBOL ) );

  BOOST_TEST_MESSAGE( " --- Testing deducting HIVE_SYMBOL" );
  HIVE_REQUIRE_THROW( db->adjust_balance( "alice", any_balance, asset( -50001, HIVE_SYMBOL ) ), fc::assert_exception );
  db->adjust_balance( "alice", any_balance, asset( -30000, HIVE_SYMBOL ) );
  db->adjust_balance( "alice", any_balance, asset( -20000, HIVE_SYMBOL ) );
  BOOST_REQUIRE_EQUAL( db->get_balance( "alice", HIVE_SYMBOL ), asset( 0, HIVE_SYMBOL ) );
  any_balance.transfer_to( hive_balance );

  BOOST_TEST_MESSAGE( " --- Testing adding HBD_SYMBOL" );
  any_balance = temp_balance( HBD_SYMBOL );
  any_balance.transfer_from( hbd_balance );
  db->adjust_balance( "alice", any_balance, asset( 100000, HBD_SYMBOL ) );
  BOOST_REQUIRE_EQUAL( db->get_balance( "alice", HBD_SYMBOL ), asset( 100000, HBD_SYMBOL ) );

  BOOST_TEST_MESSAGE( " --- Testing deducting HBD_SYMBOL" );
  HIVE_REQUIRE_THROW( db->adjust_balance( "alice", any_balance, asset( -100001, HBD_SYMBOL ) ), fc::assert_exception );
  db->adjust_balance( "alice", any_balance, asset( -50000, HBD_SYMBOL ) );
  db->adjust_balance( "alice", any_balance, asset( -25000, HBD_SYMBOL ) );
  db->adjust_balance( "alice", any_balance, asset( -25000, HBD_SYMBOL ) );
  BOOST_REQUIRE_EQUAL( db->get_balance( "alice", HBD_SYMBOL ), asset( 0, HBD_SYMBOL ) );
  any_balance.transfer_to( hbd_balance );

  db_plugin->debug_update( [&]( database& db)
  {
    db.modify( db.get_dynamic_global_properties(), [&]( dynamic_global_property_object& gpo )
    {
      gpo.burn_HIVE( hive_balance );
      gpo.burn_HBD( hbd_balance, HBD_price( 1, 1 ) );
    } );
  }, default_skip );
}

BOOST_AUTO_TEST_CASE( curation_weight_test )
{
  fc::uint128_t rshares = 856158;
  fc::uint128_t s = fc::to_uint128( 0, 2000000000000ull );
  fc::uint128_t sqrt = fc::uint128_approx_sqrt( rshares + 2 * s );
  uint64_t result = fc::uint128_to_uint64( rshares / sqrt );

  BOOST_REQUIRE_EQUAL( fc::uint128_to_uint64(sqrt), 2002250 );
  BOOST_REQUIRE_EQUAL( result, 0 );

  rshares = 0;
  sqrt = fc::uint128_approx_sqrt( rshares + 2 * s );
  result = fc::uint128_to_uint64( rshares / sqrt );

  BOOST_REQUIRE_EQUAL( fc::uint128_to_uint64(sqrt), 2002250 );
  BOOST_REQUIRE_EQUAL( result, 0 );

  result = fc::uint128_to_uint64( uint128_t( 0 ) - uint128_t( 0 ) );

  BOOST_REQUIRE_EQUAL( result, 0 );
  rshares = fc::to_uint128( 0, 3351842535167ull );

  for( int64_t i = 856158; i >= 0; --i )
  {
    uint64_t old_weight = fc::uint128_to_uint64(util::evaluate_reward_curve( rshares - i, protocol::convergent_square_root, s ));
    uint64_t new_weight = fc::uint128_to_uint64(util::evaluate_reward_curve( rshares, protocol::convergent_square_root, s ));

    BOOST_REQUIRE_LE( old_weight, new_weight );

    uint128_t w( new_weight - old_weight );

    w *= 300;
    w /= 300;
    BOOST_REQUIRE_EQUAL( fc::uint128_to_uint64(w), new_weight - old_weight );
  }

  //idump( (delta)(old_weight)(new_weight) );

}

BOOST_AUTO_TEST_CASE( fc_uint128_to_string )
{
  fc::uint128 fci(0xf);
  __uint128_t gcci(0xf);

  for (int i = 1; i < 129; ++i)
  {
    BOOST_CHECK_EQUAL( std::to_string(fci), std::to_string(gcci) );
    fci <<= 1;
    gcci <<= 1;
  }

  fci = 333;
  gcci = 333;

  for (int i = 1; i < 1001; ++i)
  {
    BOOST_CHECK_EQUAL( std::to_string(fci), std::to_string(gcci) );
    fci += 261; fci *= i;
    gcci += 261; gcci *= i;
  }

  for (int i = 1; i < 1001; ++i)
  {
    uint32_t i1 = std::rand();
    uint32_t i2 = std::rand();
    uint32_t i3 = std::rand();
    uint32_t i4 = std::rand();
    uint64_t lo = static_cast<uint64_t>(i1) << 32 | i2;
    uint64_t hi = static_cast<uint64_t>(i3) << 32 | i4;
    fci = fc::to_uint128(hi, lo);
    gcci = static_cast<__uint128_t>(hi) << 64 | lo;
    BOOST_CHECK_EQUAL( std::to_string(fci), std::to_string(gcci) );
  }

}

BOOST_AUTO_TEST_CASE( chain_object_size )
{
  BOOST_CHECK_EQUAL( sizeof( dummy ), 4u );
  BOOST_CHECK_EQUAL( sizeof( util::manabar ), 16u );
  BOOST_CHECK_EQUAL( sizeof( fc::array<share_type, HIVE_MAX_PROXY_RECURSION_DEPTH> ), 32u );
  BOOST_CHECK_EQUAL( sizeof( t_vector< delayed_votes_data > ), 32u );

  //typical elements of various objects
  BOOST_CHECK_EQUAL( sizeof( account_object::id_type ), 4u ); //hidden first element of all objects (here just an example, all are the same size)
  BOOST_CHECK_EQUAL( sizeof( account_id_type ), 4u ); //all id_refs are of the same size
  BOOST_CHECK_EQUAL( sizeof( time_point_sec ), 4u );
  BOOST_CHECK_EQUAL( sizeof( share_type ), 8u );
  BOOST_CHECK_EQUAL( sizeof( HIVE_asset ), 8u ); //all tiny assets are of the same size
  BOOST_CHECK_EQUAL( sizeof( HIVE_balance ), 8u ); //all tiny balances are of the same size
  BOOST_CHECK_EQUAL( sizeof( asset ), 16u );
  BOOST_CHECK_EQUAL( sizeof( balance ), 16u );
  BOOST_CHECK_EQUAL( sizeof( account_name_type ), 16u );
  BOOST_CHECK_EQUAL( sizeof( HBD_price ), 16u ); //all tiny prices are of the same size
  BOOST_CHECK_EQUAL( sizeof( shared_string ), 32u ); //it has dynamic component as well
  BOOST_CHECK_EQUAL( sizeof( price ), 32u );
  BOOST_CHECK_EQUAL( sizeof( t_vector< char > ), 32u ); //it has dynamic component as well, all vectors have the same static size
  BOOST_CHECK_EQUAL( sizeof( public_key_type ), 33u );
  BOOST_CHECK_EQUAL( sizeof( hive::protocol::fixed_string<16> ), 16u );
  BOOST_CHECK_EQUAL( sizeof( hive::protocol::fixed_string<24> ), 24u );
  BOOST_CHECK_EQUAL( sizeof( hive::protocol::fixed_string<32> ), 32u );
  BOOST_CHECK_EQUAL( sizeof( hive::protocol::custom_id_type ), 32u );
  BOOST_CHECK_EQUAL( alignof( hive::protocol::custom_id_type ), 16u );

  BOOST_CHECK_EQUAL( sizeof( hive::protocol::custom_json_operation ), 112u );
  BOOST_CHECK_EQUAL( alignof( hive::protocol::custom_json_operation ), 16u );
  BOOST_CHECK_EQUAL( offsetof( hive::protocol::custom_json_operation, id ), 48u );
  BOOST_CHECK_EQUAL( sizeof( hive::protocol::operation ), 352u );
  BOOST_CHECK_EQUAL( alignof( hive::protocol::operation ), 16u );

  /*
  The purpose of this test is to make you think about the impact on RAM when you make changes in chain objects.
  Also somewhat helps in catching new problems with alignment (f.e. when you added a flag member and object
  grew by 8 bytes it might be inevitable but it should prompt you to double check member placement).
  Finally, especially when you are adding new objects, you should think if there is a mechanism (resource cost or
  hard limit) that prevents use of the object creating operation in RAM attack.
  */

  //top RAM gluttons
  BOOST_CHECK_EQUAL( sizeof( comment_object ), 32u ); //85M+ growing fast
  BOOST_CHECK_EQUAL( sizeof( comment_index::MULTIINDEX_NODE_TYPE ), 80u );

  //permanent objects (no operation to remove)
  BOOST_CHECK_EQUAL( alignof( account_object ), 16u );
  BOOST_CHECK_EQUAL( sizeof( account_object ), 480u ); //1.3M+
  BOOST_CHECK_EQUAL( sizeof( account_index::MULTIINDEX_NODE_TYPE ), 688u );
  BOOST_CHECK_EQUAL( sizeof( account_authority_object ), 248u ); //as many as account_object
  BOOST_CHECK_EQUAL( sizeof( account_authority_index::MULTIINDEX_NODE_TYPE ), 312u );
  BOOST_CHECK_EQUAL( sizeof( liquidity_reward_balance_object ), 48u ); //obsolete - only created/modified up to HF12 (683 objects)
  BOOST_CHECK_EQUAL( sizeof( liquidity_reward_balance_index::MULTIINDEX_NODE_TYPE ), 144u );
  BOOST_CHECK_EQUAL( sizeof( witness_object ), 352u ); //small but potentially as many as account_object
  BOOST_CHECK_EQUAL( sizeof( witness_index::MULTIINDEX_NODE_TYPE ), 560u );

  //lasting objects (operation to create and remove, but with potential to grow)
  BOOST_CHECK_EQUAL( sizeof( vesting_delegation_object ), 24u ); //1M+ (potential of account_object squared !!!)
  BOOST_CHECK_EQUAL( sizeof( vesting_delegation_index::MULTIINDEX_NODE_TYPE ), 88u );
  BOOST_CHECK_EQUAL( sizeof( withdraw_vesting_route_object ), 48u ); //45k (potential of 10*account_object)
  BOOST_CHECK_EQUAL( sizeof( withdraw_vesting_route_index::MULTIINDEX_NODE_TYPE ), 144u );
  BOOST_CHECK_EQUAL( sizeof( witness_vote_object ), 40u ); //450k (potential of 30*account_object)
  BOOST_CHECK_EQUAL( sizeof( witness_vote_index::MULTIINDEX_NODE_TYPE ), 136u );
  BOOST_CHECK_EQUAL( sizeof( rc_direct_delegation_object ), 24u ); //in time it should become more popular than vesting delegation
  BOOST_CHECK_EQUAL( sizeof( rc_direct_delegation_index::MULTIINDEX_NODE_TYPE ), 88u );

  //buffered objects (operation to create, op/vop to remove after certain time)
  BOOST_CHECK_EQUAL( sizeof( transaction_object ), 28u ); //at most <1h> of transactions
  BOOST_CHECK_EQUAL( sizeof( transaction_index::MULTIINDEX_NODE_TYPE ), 128u );
  BOOST_CHECK_EQUAL( sizeof( vesting_delegation_expiration_object ), 24u ); //at most <5d> of undelegates
  BOOST_CHECK_EQUAL( sizeof( vesting_delegation_expiration_index::MULTIINDEX_NODE_TYPE ), 120u );
  BOOST_CHECK_EQUAL( sizeof( owner_authority_history_object ), 104u ); //at most <30d> of ownership updates
  BOOST_CHECK_EQUAL( sizeof( owner_authority_history_index::MULTIINDEX_NODE_TYPE ), 168u );
  BOOST_CHECK_EQUAL( sizeof( account_recovery_request_object ), 96u ); //at most <1d> of account recoveries
  BOOST_CHECK_EQUAL( sizeof( account_recovery_request_index::MULTIINDEX_NODE_TYPE ), 192u );
  BOOST_CHECK_EQUAL( sizeof( change_recovery_account_request_object ), 40u ); //at most <30d> of recovery account changes
  BOOST_CHECK_EQUAL( sizeof( change_recovery_account_request_index::MULTIINDEX_NODE_TYPE ), 136u );
  BOOST_CHECK_EQUAL( sizeof( comment_cashout_object ), 128u ); //at most <7d> of unpaid comments (all comments prior to HF19)
  BOOST_CHECK_EQUAL( sizeof( comment_cashout_index::MULTIINDEX_NODE_TYPE ), 192u );
  BOOST_CHECK_EQUAL( sizeof( comment_cashout_ex_object ), 64u ); //all comments up to HF19, later not used
  BOOST_CHECK_EQUAL( sizeof( comment_cashout_ex_index::MULTIINDEX_NODE_TYPE ), 128u );
  BOOST_CHECK_EQUAL( sizeof( comment_vote_object ), 40u ); //at most <7d> of votes on unpaid comments
  BOOST_CHECK_EQUAL( sizeof( comment_vote_index::MULTIINDEX_NODE_TYPE ), 72u );
  BOOST_CHECK_EQUAL( sizeof( convert_request_object ), 24u ); //at most <3.5d> of conversion requests
  BOOST_CHECK_EQUAL( sizeof( convert_request_index::MULTIINDEX_NODE_TYPE ), 120u );
  BOOST_CHECK_EQUAL( sizeof( collateralized_convert_request_object ), 32u ); //at most <3.5d> of conversion requests
  BOOST_CHECK_EQUAL( sizeof( collateralized_convert_request_index::MULTIINDEX_NODE_TYPE ), 128u );
  BOOST_CHECK_EQUAL( sizeof( escrow_object ), 104u ); //small but potentially lasting forever, limited to 255*account_object
  BOOST_CHECK_EQUAL( sizeof( escrow_index::MULTIINDEX_NODE_TYPE ), 200u );
  BOOST_CHECK_EQUAL( sizeof( savings_withdraw_object ), 104u ); //at most <3d> of saving withdrawals
  BOOST_CHECK_EQUAL( sizeof( savings_withdraw_index::MULTIINDEX_NODE_TYPE ), 232u );
  BOOST_CHECK_EQUAL( sizeof( limit_order_object ), 80u ); //at most <28d> of limit orders
  BOOST_CHECK_EQUAL( sizeof( limit_order_index::MULTIINDEX_NODE_TYPE ), 208u );
  BOOST_CHECK_EQUAL( sizeof( decline_voting_rights_request_object ), 32u ); //at most <30d> of decline requests
  BOOST_CHECK_EQUAL( sizeof( decline_voting_rights_request_index::MULTIINDEX_NODE_TYPE ), 128u );
  BOOST_CHECK_EQUAL( sizeof( proposal_object ), 136u ); //potentially infinite, but costs a lot to make (especially after HF24)
  BOOST_CHECK_EQUAL( sizeof( proposal_index::MULTIINDEX_NODE_TYPE ), 328u );
  BOOST_CHECK_EQUAL( sizeof( proposal_vote_object ), 32u ); //potentially infinite, but limited by account_object and time of proposal_object life
  BOOST_CHECK_EQUAL( sizeof( proposal_vote_index::MULTIINDEX_NODE_TYPE ), 128u );
  BOOST_CHECK_EQUAL( sizeof( recurrent_transfer_object ), 72u ); //small but potentially long lived, limited to 255*account_object
  BOOST_CHECK_EQUAL( sizeof( recurrent_transfer_index::MULTIINDEX_NODE_TYPE ), 200u );
  BOOST_CHECK_EQUAL( sizeof( rc_expired_delegation_object ), 16u ); //none most of the time (only used in very specific case)
  BOOST_CHECK_EQUAL( sizeof( rc_expired_delegation_index::MULTIINDEX_NODE_TYPE ), 80u );

  //singletons (size only affects performance)
  BOOST_CHECK_EQUAL( sizeof( reward_fund_object ), 96u );
  BOOST_CHECK_EQUAL( sizeof( reward_fund_index::MULTIINDEX_NODE_TYPE ), 160u );
  BOOST_CHECK_EQUAL( sizeof( dynamic_global_property_object ), 256u );
  BOOST_CHECK_EQUAL( sizeof( dynamic_global_property_index::MULTIINDEX_NODE_TYPE ), 288u );
  BOOST_CHECK_EQUAL( sizeof( block_summary_object ), 24u ); //always 64k objects
  BOOST_CHECK_EQUAL( sizeof( block_summary_index::MULTIINDEX_NODE_TYPE ), 56u );
  BOOST_CHECK_EQUAL( sizeof( hardfork_property_object ), 120u );
  BOOST_CHECK_EQUAL( sizeof( hardfork_property_index::MULTIINDEX_NODE_TYPE ), 152u );
#if BOOST_VERSION >= 109000 // boost::container::deque layout shrank between 1.88 and 1.90
  BOOST_CHECK_EQUAL( sizeof( feed_history_object ), 120u ); //dynamic size worth 7*24 of sizeof(HBD_price)
  BOOST_CHECK_EQUAL( sizeof( feed_history_index::MULTIINDEX_NODE_TYPE ), 152u );
#else
  BOOST_CHECK_EQUAL( sizeof( feed_history_object ), 168u ); //dynamic size worth 7*24 of sizeof(HBD_price)
  BOOST_CHECK_EQUAL( sizeof( feed_history_index::MULTIINDEX_NODE_TYPE ), 200u );
#endif
  BOOST_CHECK_EQUAL( sizeof( witness_schedule_object ), 544u );
  BOOST_CHECK_EQUAL( sizeof( witness_schedule_index::MULTIINDEX_NODE_TYPE ), 576u );
  BOOST_CHECK_EQUAL( sizeof( rc_resource_param_object ), 368u );
  BOOST_CHECK_EQUAL( sizeof( rc_resource_param_index::MULTIINDEX_NODE_TYPE ), 400u );
  BOOST_CHECK_EQUAL( sizeof( rc_pool_object ), 176u );
  BOOST_CHECK_EQUAL( sizeof( rc_pool_index::MULTIINDEX_NODE_TYPE ), 208u );
  BOOST_CHECK_EQUAL( sizeof( rc_stats_object ), 5632u ); //two objects
  BOOST_CHECK_EQUAL( sizeof( rc_stats_index::MULTIINDEX_NODE_TYPE ), 5664u );
  BOOST_CHECK_EQUAL( sizeof( rc_usage_bucket_object ), 48u ); //always HIVE_RC_WINDOW_BUCKET_COUNT objects
  BOOST_CHECK_EQUAL( sizeof( rc_usage_bucket_index::MULTIINDEX_NODE_TYPE ), 112u );

  BOOST_CHECK_EQUAL( sizeof( full_transaction_type ), 480 ); //not a chain object but potentially very numerous

}

BOOST_AUTO_TEST_CASE( seeded_index_hashers )
{
  std::vector< account_name_type > names;
  std::vector< comment_object::author_and_permlink_hash_type > permlink_keys;
  for( int i = 0; i < 64; ++i )
  {
    names.emplace_back( "name" + std::to_string( i ) );
    permlink_keys.emplace_back( fc::ripemd160::hash( "permlink" + std::to_string( i ) ) );
  }
  const auto hashes_of = []( const auto& hasher, const auto& keys )
  {
    std::vector< size_t > hashes;
    for( const auto& key : keys )
      hashes.push_back( hasher( key ) );
    return hashes;
  };

  // each newly created index default-constructs its hasher, so two of them place the same keys differently
  const account_name_hash name_hash_a, name_hash_b;
  BOOST_CHECK( hashes_of( name_hash_a, names ) != hashes_of( name_hash_b, names ) );
  const author_and_permlink_hash_hasher permlink_hash_a, permlink_hash_b;
  BOOST_CHECK( hashes_of( permlink_hash_a, permlink_keys ) != hashes_of( permlink_hash_b, permlink_keys ) );

  // the hasher is stored by value in its index, and a copy keeps the seed, so placement stays the same for its lifetime
  const account_name_hash name_hash_copy = name_hash_a;
  BOOST_CHECK( hashes_of( name_hash_a, names ) == hashes_of( name_hash_copy, names ) );
  const author_and_permlink_hash_hasher permlink_hash_copy = permlink_hash_a;
  BOOST_CHECK( hashes_of( permlink_hash_a, permlink_keys ) == hashes_of( permlink_hash_copy, permlink_keys ) );

  // equal keys built separately hash equally
  BOOST_CHECK_EQUAL( name_hash_a( account_name_type( std::string( "alice" ) ) ), name_hash_a( account_name_type( std::string( "ali" ) + "ce" ) ) );
  BOOST_CHECK_EQUAL( permlink_hash_a( fc::ripemd160::hash( std::string( "permlink0" ) ) ), hashes_of( permlink_hash_a, permlink_keys ).front() );

  // the hash is not just the leading bytes of the key, which an author can choose by searching permlinks
  size_t leading_bytes;
  std::memcpy( &leading_bytes, permlink_keys.front()._hash, sizeof( leading_bytes ) );
  BOOST_CHECK_NE( permlink_hash_a( permlink_keys.front() ), leading_bytes );
}

BOOST_AUTO_TEST_CASE( ripemd160_vectors_and_comment_keys )
{
  // RIPEMD-160 reference vectors (Dobbertin, Bosselaers, Preneel)
  BOOST_CHECK_EQUAL( fc::ripemd160::hash( std::string() ).str(), "9c1185a5c5e9fc54612808977ee8f548b2258d31" );
  BOOST_CHECK_EQUAL( fc::ripemd160::hash( std::string( "abc" ) ).str(), "8eb208f7e05d987a9b044a8e98c6b087f15a0bfc" );
  BOOST_CHECK_EQUAL( fc::ripemd160::hash( std::string( "message digest" ) ).str(), "5d0689ef49d2fae572b881b123a85ffa21595f36" );

  const account_id_type author_5( oid< account_object >( 5 ) );
  const account_id_type author_6( oid< account_object >( 6 ) );
  const account_id_type author_123456( oid< account_object >( 123456 ) );
  const std::string long_permlink = "re-a-long-permlink-that-crosses-the-sixty-four-byte-block-boundary-20261201t000000z";

  // the key of a comment is ripemd160 of "<permlink>@<author id>"; repeated, alternating and
  // partially matching keys must all give that value, whatever was computed just before
  const std::vector< std::tuple< account_id_type, std::string, std::string > > keys = {
    { author_5, "lorem", "a71d652dcb2b4acdd92065690f9c583defd4cd37" },
    { author_5, "lorem", "a71d652dcb2b4acdd92065690f9c583defd4cd37" },
    { author_5, "ipsum", "d781e5f76bae2d6ca8bc10110d6d44c73d63c038" },
    { author_6, "lorem", "4ad661d8d129db48be09a48cddf682214832d66c" },
    { author_5, "lorem", "a71d652dcb2b4acdd92065690f9c583defd4cd37" },
    { author_123456, long_permlink, "beacb09da5eecdae2a264e3ab45e2fc4a8f7f9b4" },
    { author_123456, long_permlink, "beacb09da5eecdae2a264e3ab45e2fc4a8f7f9b4" },
    { author_6, "lorem", "4ad661d8d129db48be09a48cddf682214832d66c" },
  };
  for( const auto& [ author, permlink, expected ] : keys )
  {
    BOOST_CHECK_EQUAL( comment_object::compute_author_and_permlink_hash( author, permlink ).str(), expected );
    BOOST_CHECK_EQUAL( comment_object::compute_author_and_permlink_hash( author, permlink ),
      fc::ripemd160::hash( permlink + "@" + std::to_string( author ) ) );
  }
}

BOOST_AUTO_TEST_CASE( seeded_process_local_hashers )
{
  // per-process containers keyed by user-influenced values: the pending custom op counter (account names)
  // and the fork database (block ids received from peers)
  using custom_op_count_hash = decltype( database::_pending_tx_custom_op_count )::hasher;
  std::vector< account_name_type > names;
  std::vector< block_id_type > block_ids;
  for( int i = 0; i < 64; ++i )
  {
    names.emplace_back( "name" + std::to_string( i ) );
    block_ids.emplace_back( fc::ripemd160::hash( "block" + std::to_string( i ) ) );
  }
  const auto hashes_of = []( const auto& hasher, const auto& keys )
  {
    std::vector< size_t > hashes;
    for( const auto& key : keys )
      hashes.push_back( hasher( key ) );
    return hashes;
  };

  const custom_op_count_hash name_hash_a, name_hash_b;
  BOOST_CHECK( hashes_of( name_hash_a, names ) != hashes_of( name_hash_b, names ) );
  const fork_database::block_id_hash block_hash_a, block_hash_b;
  BOOST_CHECK( hashes_of( block_hash_a, block_ids ) != hashes_of( block_hash_b, block_ids ) );

  // the old unseeded hashes were computable from the key alone
  BOOST_CHECK( hashes_of( name_hash_a, names ) != hashes_of( std::hash< account_name_type >(), names ) );
  BOOST_CHECK( hashes_of( block_hash_a, block_ids ) != hashes_of( std::hash< fc::ripemd160 >(), block_ids ) );

  // a copy keeps the seed and equal keys hash equally, so lookups find what was inserted
  const fork_database::block_id_hash block_hash_copy = block_hash_a;
  BOOST_CHECK( hashes_of( block_hash_a, block_ids ) == hashes_of( block_hash_copy, block_ids ) );
  BOOST_CHECK_EQUAL( block_hash_a( fc::ripemd160::hash( std::string( "block0" ) ) ), hashes_of( block_hash_a, block_ids ).front() );

  decltype( database::_pending_tx_custom_op_count ) counter;
  for( size_t i = 0; i < names.size(); ++i )
    counter[ names[i] ] = static_cast< uint8_t >( i );
  BOOST_REQUIRE_EQUAL( counter.size(), names.size() );
  for( size_t i = 0; i < names.size(); ++i )
    BOOST_CHECK_EQUAL( size_t( counter.at( account_name_type( "name" + std::to_string( i ) ) ) ), i );
}

BOOST_AUTO_TEST_CASE( seeded_pending_transaction_index )
{
  // ids sharing their first 8 bytes, which is all std::hash< fc::ripemd160 > looks at
  const uint32_t count = 100000;
  using pending_tx_index = decltype( database::_pending_tx_index );
  pending_tx_index index;
  for( uint32_t n = 0; n < count; ++n )
  {
    transaction_id_type id;
    id._hash[ 0 ] = 0x12345678;
    id._hash[ 1 ] = 0x9abcdef0;
    id._hash[ 2 ] = n;
    id._hash[ 3 ] = ~n;
    id._hash[ 4 ] = n * 2654435761u;
    BOOST_REQUIRE( index.insert( id ).second );
  }
  BOOST_REQUIRE_EQUAL( index.size(), count );
  size_t fullest = 0;
  for( size_t bucket = 0; bucket < index.bucket_count(); ++bucket )
    fullest = std::max( fullest, index.bucket_size( bucket ) );
  // a random hash puts about ten in the fullest bucket, the leading bytes all of them in one
  BOOST_CHECK_LE( fullest, 64u );

  // each set draws its own seed; a copy keeps it, so lookups find what was inserted
  const pending_tx_index::hasher hash_a, hash_b;
  const pending_tx_index::hasher hash_copy = hash_a;
  const transaction_id_type id = fc::ripemd160::hash( std::string( "transaction" ) );
  BOOST_CHECK_NE( hash_a( id ), hash_b( id ) );
  BOOST_CHECK_EQUAL( hash_a( id ), hash_copy( id ) );
  BOOST_CHECK( index.find( *index.begin() ) != index.end() );
}

BOOST_AUTO_TEST_CASE( fc_static_variant_alignment )
{
  BOOST_CHECK_EQUAL( sizeof(__test_for_alignment), 80u );
  BOOST_CHECK_EQUAL( alignof(__test_for_alignment), 16u );

  using test_static_variant = static_variant<int, char, __test_for_alignment>;

  BOOST_CHECK_EQUAL( alignof(test_static_variant), 16u );
  BOOST_CHECK_EQUAL( alignof(static_variant<int, char>), 8u ); //we could actually make it 4

  test_static_variant t[2];
  t[0] = __test_for_alignment();
  t[1] = __test_for_alignment();
  t[0].get<__test_for_alignment>().m2 = t[1].get<__test_for_alignment>().m4;
  t[0].get<__test_for_alignment>().m4 = t[1].get<__test_for_alignment>().m2;
  BOOST_CHECK_EQUAL( t[0].get<__test_for_alignment>().m2, t[1].get<__test_for_alignment>().m4 );
  BOOST_CHECK_EQUAL( t[0].get<__test_for_alignment>().m4, t[1].get<__test_for_alignment>().m2 );
}

BOOST_AUTO_TEST_CASE( fc_optional_alignment )
{
  using test_optional = fc::optional<__test_for_alignment>;

  BOOST_CHECK_EQUAL( alignof(test_optional), 16u );
  BOOST_CHECK_EQUAL( alignof(fc::optional<int>), 4u );

  test_optional t[2];
  t[0] = __test_for_alignment();
  t[1] = __test_for_alignment();
  t[0]->m2 = t[1]->m4;
  t[0]->m4 = t[1]->m2;
  BOOST_CHECK_EQUAL( t[0]->m2, t[1]->m4 );
  BOOST_CHECK_EQUAL( t[0]->m4, t[1]->m2 );
}

BOOST_AUTO_TEST_CASE( fc_json_integer_formatting )
{
  {
    const fc::variant v(std::vector<int64_t>{ fc::json::json_integer_limits::max_positive_value + 1,
                                              fc::json::json_integer_limits::max_negative_value - 1,
                                              fc::json::json_integer_limits::max_positive_value,
                                              fc::json::json_integer_limits::max_negative_value});

    const string legacy_generator_formating_pattern = "[9007199254740992,-9007199254740992,9007199254740991,-9007199254740991]";
    BOOST_CHECK_EQUAL(fc::json::to_string(v, fc::json::output_formatting::legacy_generator), legacy_generator_formating_pattern);
    const string stringify_generator_formating_pattern = "[\"9007199254740992\",\"-9007199254740992\",9007199254740991,-9007199254740991]";
    BOOST_CHECK_EQUAL(fc::json::to_string(v, fc::json::output_formatting::stringify_large_ints_and_doubles), stringify_generator_formating_pattern);
  }

  {
    const fc::variant v(std::vector<uint64_t>{fc::json::json_integer_limits::max_positive_value + 1, fc::json::json_integer_limits::max_positive_value});

    const string legacy_generator_formating_pattern = "[9007199254740992,9007199254740991]";
    BOOST_CHECK_EQUAL(fc::json::to_string(v, fc::json::output_formatting::legacy_generator), legacy_generator_formating_pattern);
    const string stringify_generator_formating_pattern = "[\"9007199254740992\",9007199254740991]";
    BOOST_CHECK_EQUAL(fc::json::to_string(v, fc::json::output_formatting::stringify_large_ints_and_doubles), stringify_generator_formating_pattern);
  }
}

BOOST_AUTO_TEST_CASE( create_array_from_fc_json )
{
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\", \"object_4\"]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 4);
  }
  {
    const std::string json = "[    \n\"object_1\"\t\n\t  ,\t\n    \"object_2\"         ,\n\t\n \"object_3\",\t\t\t\n\n\n \"object_4\"\n\n\n\n\t\t, 6, 10\n\n]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 6);
    BOOST_CHECK_EQUAL(array[0].as_string(), "object_1");
    BOOST_CHECK_EQUAL(array[1].as_string(), "object_2");
    BOOST_CHECK_EQUAL(array[2].as_string(), "object_3");
    BOOST_CHECK_EQUAL(array[3].as_string(), "object_4");
    BOOST_CHECK_EQUAL(array[4].as_uint64(), 6);
    BOOST_CHECK_EQUAL(array[5].as_uint64(), 10);
  }
  {
    const std::string json = "[\"object_1\", \"obj,ect_2\", \"object_3\", \"object_4\"]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 4);
    BOOST_CHECK_EQUAL(array[1].as_string(), "obj,ect_2");
  }
  {
    const std::string json = "[\"object_1\", {\"k1\":\"v1\", \"k2\":\"v2\"}, \"object_2\", \"object_3\"]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 4);
  }
  {
    const std::string json = "[]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK(array.empty());
  }
  {
    const std::string json = "[\"\"]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 1);
    BOOST_CHECK_EQUAL(array[0].as_string(), "");
  }
  {
    const std::string json = "[[1,2,3,\"object_1\"]]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::full).get_array());
    BOOST_CHECK_EQUAL(array.size(), 1);
    fc::variants array_in_array;
    BOOST_CHECK_NO_THROW(array_in_array = array[0].get_array());
    BOOST_CHECK_EQUAL(array_in_array[0].as_uint64(), 1);
    BOOST_CHECK_EQUAL(array_in_array[1].as_uint64(), 2);
    BOOST_CHECK_EQUAL(array_in_array[2].as_uint64(), 3);
    BOOST_CHECK_EQUAL(array_in_array[3].as_string(), "object_1");
  }
  {
    const std::string json = "[\"object_1\" \"object_2\" \"object_3\" \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\" \"object_3\" \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\" \n \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\" \t \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\" . \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[,\"object_1\", \"object_2\", \"object_3\", \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\", \"object_4\",]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\" , \"object_4\"";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::eof_exception);
  }
  {
    const std::string json = "\"object_1\", \"object_2\", \"object_3\" , \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::bad_cast_exception);
  }
  {
    const std::string json = "[\"object_1\",, \"object_3\" , \"object_4\"]";
    BOOST_CHECK_THROW(fc::json::from_string(json, fc::json::format_validation_mode::full).get_array(), fc::parse_error_exception);
  }
  {
    const std::string json = "[\"object_1\", \"object_2\", \"object_3\", \"object_4\",]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::relaxed /* json_validation_mode */).get_array());
    BOOST_CHECK_EQUAL(array.size(), 4);
  }
  {
    const std::string json = "[\"object_1\" \"object_2\" \"object_3\" \"object_4\"]";
    fc::variants array;
    BOOST_CHECK_NO_THROW(array = fc::json::from_string(json, fc::json::format_validation_mode::relaxed /* json_validation_mode */).get_array());
    BOOST_CHECK_EQUAL(array.size(), 4);
    BOOST_CHECK_EQUAL(array[0].as_string(), "object_1");
    BOOST_CHECK_EQUAL(array[1].as_string(), "object_2");
    BOOST_CHECK_EQUAL(array[2].as_string(), "object_3");
    BOOST_CHECK_EQUAL(array[3].as_string(), "object_4");
  }
}

BOOST_AUTO_TEST_CASE( fc_json_is_valid )
{
  BOOST_CHECK(fc::json::is_valid("[\"object_1\", \"object_2\", \"object_3\", \"object_4\",]", fc::json::format_validation_mode::relaxed));
  BOOST_CHECK(!fc::json::is_valid("[\"object_1\", \"object_2\", \"object_3\", \"object_4\",]", fc::json::format_validation_mode::full));
  BOOST_CHECK(fc::json::is_valid("[\"object_1\" \"object_2\" \"object_3\" \"object_4\"]", fc::json::format_validation_mode::relaxed));
  BOOST_CHECK(!fc::json::is_valid("[\"object_1\" \"object_2\" \"object_3\" \"object_4\"]", fc::json::format_validation_mode::full));
}

BOOST_AUTO_TEST_CASE( decoding_types_mechanism_test )
{
  hive::chain::util::decoded_types_data_storage dtds;

  /* At the beginning we shouldn't have any decoded type data. */
  BOOST_CHECK( dtds.get_decoded_types_data_map().empty() );

  /* Fundamental types - these types are not decoded by decoding mechanism, so decoding types data map should be empty. */
  dtds.register_new_type<int>();
  dtds.register_new_type<float>();
  dtds.register_new_type<double>();
  BOOST_CHECK( dtds.get_decoded_types_data_map().empty() );

  /* Trivial types - like std::less. In this case, we analyse template parameters. In case of fundamental type we again ignore it, but second type should be decoded.*/
  dtds.register_new_type<std::less<int>>();
  dtds.register_new_type<std::less<hive::chain::witness_object::witness_schedule_type>>();
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 1 );

  {
    /* hive::chain::witness_object::witness_schedule_type is a reflected enum, so we can get some data about it. */
    const hive::chain::util::decoded_type_data& reflected_enum_data = dtds.get_decoded_type_data<hive::chain::witness_object::witness_schedule_type>();
    BOOST_CHECK( reflected_enum_data.reflected );
    BOOST_CHECK( !reflected_enum_data.members );
    BOOST_CHECK( reflected_enum_data.enum_values );
    BOOST_CHECK_EQUAL( reflected_enum_data.checksum, "8826d3384e563df375fae0b2e00e23d61dee90d8" );
    BOOST_CHECK_EQUAL( reflected_enum_data.name, "hive::chain::witness_object::witness_schedule_type" );

    const hive::chain::util::decoded_type_data::enum_values_vector_t& enum_values_for_type = *reflected_enum_data.enum_values;
    BOOST_CHECK( !enum_values_for_type.empty() );

    const hive::chain::util::decoded_type_data::enum_values_vector_t specific_enum_values_pattern{{"elected", 0},{"timeshare", 1}, {"miner", 2}, {"none", 3}};

    BOOST_CHECK_EQUAL( enum_values_for_type.size(), specific_enum_values_pattern.size() );

    for (size_t i = 0; i < specific_enum_values_pattern.size(); ++i)
    {
      BOOST_CHECK_EQUAL(enum_values_for_type[i].first, specific_enum_values_pattern[i].first);
      BOOST_CHECK_EQUAL(enum_values_for_type[i].second, specific_enum_values_pattern[i].second);
    }

    const hive::chain::util::serialized_type_data& serialized_enum_data = dtds.get_serialized_type_data<hive::chain::witness_object::witness_schedule_type>();
    BOOST_CHECK_EQUAL( serialized_enum_data.name, "hive::chain::witness_object::witness_schedule_type" );
    BOOST_CHECK_EQUAL( serialized_enum_data.kind, "enum" );
    const hive::chain::util::serialized_type_data::entries_vector_t serialized_enum_entries_pattern{{"elected", "0"}, {"timeshare", "1"}, {"miner", "2"}, {"none", "3"}};
    BOOST_CHECK( serialized_enum_data.entries == serialized_enum_entries_pattern );
  }

  /*
    Boost types except index are non reflected which should be added to map. We don't analyse template arguments which are passed to these types.
    In this case, std::string doesn't have decoder (at the time when this comment was written), so if it would be analysed, build error should occur.
    fc::array has a decoder, so if it would be analysed, one more type should be in map.
  */
  dtds.register_new_type<boost::container::basic_string<char>>();
  dtds.register_new_type<boost::container::flat_map<int, std::string>>();
  dtds.register_new_type<boost::container::flat_set<std::string>>();
  dtds.register_new_type<boost::container::deque<char>>();
  dtds.register_new_type<boost::container::vector<fc::array<float, 5>>>();

  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 6 );

  {
    const hive::chain::util::decoded_type_data& decoded_boost_type = dtds.get_decoded_type_data<boost::container::flat_map<int, std::string>>();

    BOOST_CHECK( !decoded_boost_type.reflected );
    BOOST_CHECK_EQUAL( decoded_boost_type.checksum, "14ac59e65d8cf4341dc8fb7e6d3404a95ab9f5a0");
    BOOST_CHECK_EQUAL( decoded_boost_type.name, "boost::container::flat_map<int, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, std::less<int>, void>");
    BOOST_CHECK( !decoded_boost_type.members );
    BOOST_CHECK( !decoded_boost_type.enum_values );

    /* Serialization of a container is described by its kind and element types only - without comparator and allocator. */
    const hive::chain::util::serialized_type_data& serialized_boost_type = dtds.get_serialized_type_data<boost::container::flat_map<int, std::string>>();
    BOOST_CHECK_EQUAL( serialized_boost_type.name, "boost::container::flat_map<int32_t, std::basic_string<char>>" );
    BOOST_CHECK_EQUAL( serialized_boost_type.kind, "container" );
    const hive::chain::util::serialized_type_data::entries_vector_t serialized_boost_entries_pattern{
      {"container", "boost::container::flat_map"}, {"key", "int32_t"}, {"mapped", "std::basic_string<char>"}};
    BOOST_CHECK( serialized_boost_type.entries == serialized_boost_entries_pattern );
  }

  /*
    Decoding an index - boost::multi_index::multi_index_container.
    New non reflected type is added to map + we decode the key type of the index. During this process, at least one more type should be added to map.
    Test case - decode hive::chain::decline_voting_rights_request_index.
    There should be 6 more decoded types: index, decline_voting_rights_request_object, object's oid, fc::time_point_sec,, fc::erpair, fixed_string_impl.
  */

  dtds.register_new_type<hive::chain::decline_voting_rights_request_index>();
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 12 );
  {
    const hive::chain::util::decoded_type_data& decoded_type_data = dtds.get_decoded_type_data<hive::chain::decline_voting_rights_request_object>();

    BOOST_CHECK( decoded_type_data.reflected );
    BOOST_CHECK( !decoded_type_data.enum_values );
    BOOST_CHECK( decoded_type_data.members );
    BOOST_CHECK_EQUAL( decoded_type_data.checksum, "4a7b6e131317bdbf49e169e959f913c5e837fdaa" );
    BOOST_CHECK_EQUAL( decoded_type_data.name, "hive::chain::decline_voting_rights_request_object" );

    const hive::chain::util::decoded_type_data::members_vector_t& type_members = *decoded_type_data.members;
    BOOST_CHECK( !type_members.empty() );

    const hive::chain::util::decoded_type_data::members_vector_t type_members_pattern
      {{.type = "chainbase::oid<hive::chain::decline_voting_rights_request_object>", .name = "id", .offset = 0},
       {.type = "hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >", .name = "account", .offset = 8},
       {.type = "fc::time_point_sec", .name = "effective_date", .offset = 24}};

    BOOST_CHECK_EQUAL( type_members.size(), type_members_pattern.size() );

    for (size_t i = 0; i < type_members_pattern.size(); ++i)
    {
      BOOST_CHECK_EQUAL(type_members[i].type, type_members_pattern[i].type);
      BOOST_CHECK_EQUAL(type_members[i].name, type_members_pattern[i].name);
      BOOST_CHECK_EQUAL(type_members[i].offset, type_members_pattern[i].offset);
    }

    const hive::chain::util::decoded_type_data& decoded_index_data = dtds.get_decoded_type_data<hive::chain::decline_voting_rights_request_index>();
    BOOST_CHECK( !decoded_index_data.reflected );

    const hive::chain::util::serialized_type_data& serialized_type_data = dtds.get_serialized_type_data<hive::chain::decline_voting_rights_request_object>();
    BOOST_CHECK_EQUAL( serialized_type_data.kind, "struct" );
    const hive::chain::util::serialized_type_data::entries_vector_t serialized_members_pattern{
      {"id", "chainbase::oid<hive::chain::decline_voting_rights_request_object>"},
      {"account", "hive::protocol::fixed_string<16>"},
      {"effective_date", "fc::time_point_sec"}};
    BOOST_CHECK( serialized_type_data.entries == serialized_members_pattern );

    /* Index specification and allocator of the index are not part of its serialization. */
    const hive::chain::util::serialized_type_data& serialized_index_data = dtds.get_serialized_type_data<hive::chain::decline_voting_rights_request_index>();
    BOOST_CHECK_EQUAL( serialized_index_data.name, "boost::multi_index::multi_index_container<hive::chain::decline_voting_rights_request_object>" );
    BOOST_CHECK_EQUAL( serialized_index_data.kind, "container" );
    const hive::chain::util::serialized_type_data::entries_vector_t serialized_index_pattern{
      {"container", "boost::multi_index::multi_index_container"}, {"element", "hive::chain::decline_voting_rights_request_object"}};
    BOOST_CHECK( serialized_index_data.entries == serialized_index_pattern );

    const hive::chain::util::decoded_type_data& decoded_type_data_tps = dtds.get_decoded_type_data<fc::time_point_sec>();
    BOOST_CHECK( !decoded_type_data_tps.reflected );

    const hive::chain::util::decoded_type_data& decoded_type_data_fcerpair = dtds.get_decoded_type_data<fc::erpair< uint64_t, uint64_t >>();
    BOOST_CHECK( !decoded_type_data_fcerpair.reflected );

    BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 12 ); // there should be no new types in map, because object is already decoded because index was decoded.
  }

  /* Decoding type for which specific decored is defined. For fc::ripemd160, only one decoded type data should be added to map. */
  dtds.register_new_type<fc::ripemd160>();
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 13 );
  {
    const hive::chain::util::decoded_type_data& decoded_non_reflected_type = dtds.get_decoded_type_data<fc::ripemd160>();
    BOOST_CHECK( !decoded_non_reflected_type.reflected );
    BOOST_CHECK( !decoded_non_reflected_type.members );
    BOOST_CHECK( !decoded_non_reflected_type.enum_values );
    BOOST_CHECK_EQUAL( decoded_non_reflected_type.checksum, "686344869324c953019f65bef15816ca48c831d4" );
    BOOST_CHECK_EQUAL( decoded_non_reflected_type.name, "fc::ripemd160" );
  }

  /*
    Decoding reflected type - account_object. This type contains other reflected and non reflected object.
    We should have new types like: hive::protocol::public_key_type (reflected) and hive::chain::account_object (reflected).
  */
  dtds.register_new_type<hive::chain::account_object>();
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 31 );
  {
    const hive::chain::util::decoded_type_data& decoded_public_key_type = dtds.get_decoded_type_data<hive::protocol::public_key_type>();

    BOOST_CHECK( decoded_public_key_type.reflected );
    BOOST_CHECK( !decoded_public_key_type.enum_values );
    BOOST_CHECK( decoded_public_key_type.members );
    BOOST_CHECK_EQUAL( decoded_public_key_type.checksum, "38291cd86abadb70465af3c4c07a16cd9a9b723c" );
    BOOST_CHECK_EQUAL( decoded_public_key_type.name, "hive::protocol::public_key_type" );

    const hive::chain::util::decoded_type_data::members_vector_t& public_key_members = *decoded_public_key_type.members;

    BOOST_CHECK( !public_key_members.empty() );

    const hive::chain::util::decoded_type_data::members_vector_t public_key_members_pattern {{.type = "fc::array<char, 33ul>", .name = "key_data", .offset = 0}};
    BOOST_CHECK_EQUAL( public_key_members.size(), public_key_members_pattern.size() );

    for (size_t i = 0; i < public_key_members_pattern.size(); ++i)
    {
      BOOST_CHECK_EQUAL(public_key_members[i].type, public_key_members_pattern[i].type);
      BOOST_CHECK_EQUAL(public_key_members[i].name, public_key_members_pattern[i].name);
      BOOST_CHECK_EQUAL(public_key_members[i].offset, public_key_members_pattern[i].offset);
    }

    const hive::chain::util::decoded_type_data& decoded_fc_array = dtds.get_decoded_type_data<fc::array<char,33>>();
    BOOST_CHECK( !decoded_fc_array.reflected );

    const hive::chain::util::serialized_type_data::entries_vector_t serialized_public_key_pattern{{"key_data", "fc::array<char, 33>"}};
    BOOST_CHECK( dtds.get_serialized_type_data<hive::protocol::public_key_type>().entries == serialized_public_key_pattern );

    const hive::chain::util::decoded_type_data& decoded_account_object = dtds.get_decoded_type_data<hive::chain::account_object>();
    BOOST_CHECK( decoded_account_object.reflected );
    BOOST_CHECK( !decoded_account_object.enum_values );
    BOOST_CHECK( decoded_account_object.members );
    BOOST_CHECK_EQUAL( decoded_account_object.members->size(), 58 );
  }

  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 31 ); // decoded types map size shouldn't change.

  BOOST_CHECK_NO_THROW(dtds.register_new_type<fc::static_variant<>>());
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 32 );
  BOOST_CHECK_NO_THROW(dtds.register_new_type<fc::static_variant<int>>());
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 33 );
  BOOST_CHECK_NO_THROW((dtds.register_new_type<fc::static_variant<fc::erpair<fc::sha256, long>, fc::erpair<double, long double>, fc::erpair<float, long>>>()));
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 38 );
  {
    /* Alternatives of a static_variant in order; `long` and floating point types are named by their width. */
    const hive::chain::util::serialized_type_data& serialized_variant = dtds.get_serialized_type_data<fc::static_variant<fc::erpair<fc::sha256, long>, fc::erpair<double, long double>, fc::erpair<float, long>>>();
    BOOST_CHECK_EQUAL( serialized_variant.name, "fc::static_variant<fc::erpair<fc::sha256, int64_t>, fc::erpair<float64_t, float128_t>, fc::erpair<float32_t, int64_t>>" );
    BOOST_CHECK_EQUAL( serialized_variant.kind, "static_variant" );
    const hive::chain::util::serialized_type_data::entries_vector_t serialized_variant_pattern{
      {"0", "fc::erpair<fc::sha256, int64_t>"}, {"1", "fc::erpair<float64_t, float128_t>"}, {"2", "fc::erpair<float32_t, int64_t>"}};
    BOOST_CHECK( serialized_variant.entries == serialized_variant_pattern );
  }
  BOOST_CHECK_NO_THROW(dtds.register_new_type<fc::sha256>());
  BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 38 );
  {
    BOOST_CHECK_NO_THROW(dtds.register_new_type<hive::void_t>());
    BOOST_CHECK_EQUAL( dtds.get_decoded_types_data_map().size(), 39 );
    const hive::chain::util::decoded_type_data& decoded_hive_void_t =dtds.get_decoded_type_data<hive::void_t>();
    BOOST_CHECK( decoded_hive_void_t.reflected );
    BOOST_CHECK( !decoded_hive_void_t.enum_values );
    BOOST_CHECK( decoded_hive_void_t.members->empty() );
  }
}

BOOST_AUTO_TEST_CASE( decoded_type_data_json_operations )
{
  hive::chain::util::decoded_types_data_storage dtds;
  {
    // 1. reflected enum.
    dtds.register_new_type<hive::chain::witness_object::witness_schedule_type>();
    const hive::chain::util::decoded_type_data& decoded_witness_schedule_type = dtds.get_decoded_type_data<hive::chain::witness_object::witness_schedule_type>();
    const std::string decoded_witness_schedule_type_str = fc::json::to_string(decoded_witness_schedule_type);

    hive::chain::util::decoded_type_data created_decoded_witness_schedule_type(decoded_witness_schedule_type_str);
    BOOST_CHECK_EQUAL(created_decoded_witness_schedule_type.checksum, decoded_witness_schedule_type.checksum);
    BOOST_CHECK_EQUAL(created_decoded_witness_schedule_type.name, decoded_witness_schedule_type.name);
    BOOST_CHECK_EQUAL(created_decoded_witness_schedule_type.reflected, decoded_witness_schedule_type.reflected);
    BOOST_CHECK(created_decoded_witness_schedule_type.enum_values);
    BOOST_CHECK(decoded_witness_schedule_type.enum_values);
    BOOST_CHECK(!created_decoded_witness_schedule_type.members);
    BOOST_CHECK(!decoded_witness_schedule_type.members);
    BOOST_CHECK_EQUAL(created_decoded_witness_schedule_type.enum_values->size(), decoded_witness_schedule_type.enum_values->size());
    BOOST_CHECK_EQUAL(fc::json::to_string(created_decoded_witness_schedule_type), decoded_witness_schedule_type_str);
  }
  {
    // 2. reflected type.
    dtds.register_new_type<hive::chain::decline_voting_rights_request_object>();
    const hive::chain::util::decoded_type_data& decoded_decline_voting_rights_request_object = dtds.get_decoded_type_data<hive::chain::decline_voting_rights_request_object>();
    const std::string decoded_decline_voting_rights_request_object_str = fc::json::to_string(decoded_decline_voting_rights_request_object);
    hive::chain::util::decoded_type_data created_decoded_decline_voting_rights_request_object(decoded_decline_voting_rights_request_object_str);

    BOOST_CHECK_EQUAL(created_decoded_decline_voting_rights_request_object.checksum, decoded_decline_voting_rights_request_object.checksum);
    BOOST_CHECK_EQUAL(created_decoded_decline_voting_rights_request_object.name, decoded_decline_voting_rights_request_object.name);
    BOOST_CHECK_EQUAL(created_decoded_decline_voting_rights_request_object.reflected, decoded_decline_voting_rights_request_object.reflected);
    BOOST_CHECK(!created_decoded_decline_voting_rights_request_object.enum_values);
    BOOST_CHECK(!decoded_decline_voting_rights_request_object.enum_values);
    BOOST_CHECK(created_decoded_decline_voting_rights_request_object.members);
    BOOST_CHECK(decoded_decline_voting_rights_request_object.members);
    BOOST_CHECK_EQUAL(created_decoded_decline_voting_rights_request_object.members->size(), decoded_decline_voting_rights_request_object.members->size());
    BOOST_CHECK_EQUAL(fc::json::to_string(created_decoded_decline_voting_rights_request_object), decoded_decline_voting_rights_request_object_str);
  }
  {
    // 3. Non reflected type.
    dtds.register_new_type<fc::time_point_sec>();
    const hive::chain::util::decoded_type_data& decoded_time_point_sec = dtds.get_decoded_type_data<fc::time_point_sec>();
    const std::string decoded_time_point_sec_str = fc::json::to_string(decoded_time_point_sec);
    hive::chain::util::decoded_type_data created_decoded_time_point_sec(decoded_time_point_sec_str);

    BOOST_CHECK_EQUAL(created_decoded_time_point_sec.checksum, decoded_time_point_sec.checksum);
    BOOST_CHECK_EQUAL(created_decoded_time_point_sec.name, decoded_time_point_sec.name);
    BOOST_CHECK_EQUAL(created_decoded_time_point_sec.reflected, decoded_time_point_sec.reflected);
    BOOST_CHECK(!created_decoded_time_point_sec.members);
    BOOST_CHECK(!created_decoded_time_point_sec.enum_values);
    BOOST_CHECK_EQUAL(fc::json::to_string(created_decoded_time_point_sec), decoded_time_point_sec_str);
  }
  {
    // 4. Error while creating  reflected or nonreflected decoded type.
   BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(""), fc::invalid_arg_exception);
   {
    fc::variant_object_builder builder;
    builder("name","asdf")("checksum","zxcv")("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",false)("name","zxcv")("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",false)("checksum","asdf")("size_of","1")("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",false)("checksum","asdf")("name","zxcv")("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",false)("checksum","asdf")("size_of","1")("name","zxcv");
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf");
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("enum_values", fc::variant_object());
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::bad_cast_exception);
   }
   {
    fc::variant_object_builder builder;
    hive::chain::util::decoded_type_data::enum_values_vector_t enum_pattern{{"asdf", 1}, {"zxcv", 2}};
    builder("reflected",false)("name","zxcv")("checksum","asdf")("enum_values", enum_pattern);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("enum_values", {})("size_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("enum_values", {})("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("members", fc::variant_object())("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::bad_cast_exception);
   }
   {
    fc::variant_object_builder builder;
    builder("reflected",true)("name","zxcv")("checksum","asdf")("members", {})("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    hive::chain::util::decoded_type_data::members_vector_t members_pattern{{.type="zxcv",.name="asdf",.offset=0}};
    builder("reflected",false)("name","zxcv")("checksum","asdf")("members", members_pattern)("size_of",1)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    hive::chain::util::decoded_type_data::members_vector_t members_pattern{{.type="zxcv",.name="asdf",.offset=0}};
    builder("reflected",true)("name","zxcv")("checksum","asdf")("members", members_pattern)("align_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
   {
    fc::variant_object_builder builder;
    hive::chain::util::decoded_type_data::members_vector_t members_pattern{{.type="zxcv",.name="asdf",.offset=0}};
    builder("reflected",true)("name","zxcv")("checksum","asdf")("members", members_pattern)("size_of",1);
    BOOST_CHECK_THROW(hive::chain::util::decoded_type_data(fc::json::to_string(builder.get())), fc::invalid_arg_exception);
   }
  }
  {
    // 5. Generate json by decoded_types_data_storage. Comparing method should return true - data generated by json is the same data which is kept in map.
    const std::string current_decoded_types_data_in_json = dtds.generate_decoded_types_data_json_string();
    const std::string json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"size_of\":4,\"align_of\":4,\"checksum\":\"cd1883f4c4665b69da64199ce965393405513f21\",\"reflected\":false},"
      "{\"name\":\"fc::erpair<unsigned long, unsigned long>\",\"size_of\":16,\"align_of\":8,\"checksum\":\"00b25a6ab8226db3a31e2582dc70e0b8f508ba21\",\"reflected\":false},"
      "{\"name\":\"fc::time_point_sec\",\"size_of\":4,\"align_of\":4,\"checksum\":\"caf66a3ac4e50b6f285ada8954de203a54ac98cf\",\"reflected\":false},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"size_of\":32,\"align_of\":8,\"checksum\":\"4a7b6e131317bdbf49e169e959f913c5e837fdaa\",\"reflected\":true,\"members\":["
        "{\"type\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"name\":\"id\",\"offset\":0},"
        "{\"type\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"name\":\"account\",\"offset\":8},"
        "{\"type\":\"fc::time_point_sec\",\"name\":\"effective_date\",\"offset\":24}]},"
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"checksum\":\"8826d3384e563df375fae0b2e00e23d61dee90d8\",\"reflected\":true,\"enum_values\":["
        "[\"elected\",0],[\"timeshare\",1],[\"miner\",2],[\"none\",3]]},"
      "{\"name\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"size_of\":16,\"align_of\":8,\"checksum\":\"e7a2f4780f492fef01378693217d9e7358757dcd\",\"reflected\":false}"
      "]";

    BOOST_CHECK_EQUAL(current_decoded_types_data_in_json, json_pattern);
    const auto response = dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(current_decoded_types_data_in_json);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::state_definitions_matches);
    BOOST_CHECK(response.second.empty());
  }
  // 6. passing json which should not match to current decoded types map data and error should be thrown.
  {
    
    const std::string wrong_json_pattern = "["
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"enum_values\":["
        "[\"elected\",0],[\"timeshare\",1],[\"miner\",2],[\"none\",3]],"
        "\"name\":\"N4hive5chain14witness_object21witness_schedule_typeE\",\"checksum\":\"8826d3384e563df375fae0b2e00e23d61dee90d5\",\"reflected\":true},"
      "{\"size_of\":4,\"align_of\":4,\"name\":\"hive::protocol::votable_asset_info_v1\",\"checksum\":\"54476168fefcb79dfec29bf9ac036acaf11f0a92\",\"reflected\":false}"
      "]";
    const auto response = dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(wrong_json_pattern);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::mismatch_throw_error);

    const std::string response_pattern =
    "Amount of decoded types differs from amount of loaded decoded types. Current amount of decoded types: 6, loaded amount of decoded types: 2\n"
    "Type is in current decoded types map but not in loaded decoded types map: chainbase::oid<hive::chain::decline_voting_rights_request_object>\n"
    "Type is in current decoded types map but not in loaded decoded types map: fc::erpair<unsigned long, unsigned long>\n"
    "Type is in current decoded types map but not in loaded decoded types map: fc::time_point_sec\n"
    "Type is in current decoded types map but not in loaded decoded types map: hive::chain::decline_voting_rights_request_object\n"
    "Reflected type: hive::chain::witness_object::witness_schedule_type has checksum: 8826d3384e563df375fae0b2e00e23d61dee90d8, which diffs from loaded type: 8826d3384e563df375fae0b2e00e23d61dee90d5\n"
    "Type is in current decoded types map but not in loaded decoded types map: hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\n"
    "Type is in loaded decoded types map but not in current decoded types map: hive::protocol::votable_asset_info_v1\n";

    BOOST_CHECK_EQUAL(response.second, response_pattern);
  }

  {
    const std::string wrong_json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"size_of\":4,\"align_of\":4,\"checksum\":\"cd1883f4c4665b69da64199ce965393405513f21\",\"reflected\":false},"
      "{\"name\":\"fc::erpair<unsigned long, unsigned long>\",\"size_of\":16,\"align_of\":8,\"checksum\":\"00b25a6ab8226db3a31e2582dc70e0b8f508ba21\",\"reflected\":false},"
      "{\"name\":\"fc::time_point_sec\",\"size_of\":4,\"align_of\":4,\"checksum\":\"caf66a3ac4e50b6f285ada8954de203a54ac98cf\",\"reflected\":false},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"size_of\":32,\"align_of\":8,\"checksum\":\"4a7b6e131317bdbf49e169e959f913c5e837fcad\",\"reflected\":true,\"members\":["
        "{\"type\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"name\":\"id\",\"offset\":0},"
        "{\"type\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"name\":\"account\",\"offset\":8},"
        "{\"type\":\"fc::time_point_sec\",\"name\":\"effective_date\",\"offset\":24},"
        "{\"type\":\"fake_type\",\"name\":\"fake_name\",\"offset\":32}]},"
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"checksum\":\"8826d3384e563df375fae0b2e00e23d61dee90d8\",\"reflected\":true,\"enum_values\":["
        "[\"elected\",0],[\"timeshare\",1],[\"miner\",2],[\"none\",3]]},"
      "{\"name\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"size_of\":16,\"align_of\":8,\"checksum\":\"e7a2f4780f492fef01378693217d9e7358757dcd\",\"reflected\":false}"
      "]";
    const auto response = dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(wrong_json_pattern);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::mismatch_throw_error);
    const std::string response_pattern =
    "Reflected type: hive::chain::decline_voting_rights_request_object has checksum: 4a7b6e131317bdbf49e169e959f913c5e837fdaa, which diffs from loaded type: 4a7b6e131317bdbf49e169e959f913c5e837fcad\n";

    BOOST_CHECK_EQUAL(response.second, response_pattern);
  }

  {
    const std::string wrong_json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"size_of\":4,\"align_of\":4,\"checksum\":\"cd1883f4c4665b69da64199ce965393405513f21\",\"reflected\":false},"
      "{\"name\":\"fc::erpair<unsigned long, unsigned long>\",\"size_of\":16,\"align_of\":8,\"checksum\":\"00b25a6ab8226db3a31e2582dc70e0b8f508ba21\",\"reflected\":false},"
      "{\"name\":\"fc::time_point_sec\",\"size_of\":4,\"align_of\":4,\"checksum\":\"caf66a3ac4e50b6f285ada8954de203a54ac98cf\",\"reflected\":false},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"size_of\":32,\"align_of\":8,\"checksum\":\"4a7b6e131317bdbf49e169e959f913c5e837fdaa\",\"reflected\":true,\"members\":["
        "{\"type\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"name\":\"id\",\"offset\":0},"
        "{\"type\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"name\":\"account\",\"offset\":8},"
        "{\"type\":\"fc::time_point_sec\",\"name\":\"effective_date\",\"offset\":24}]},"
      "{\"name\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"size_of\":16,\"align_of\":8,\"checksum\":\"e7a2f4780f492fef01378693217d9e7358757dcd\",\"reflected\":false}"
      "]";

    const auto response = dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(wrong_json_pattern);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::mismatch_throw_error);

    const std::string response_pattern =
    "Amount of decoded types differs from amount of loaded decoded types. Current amount of decoded types: 6, loaded amount of decoded types: 5\n"
    "Type is in current decoded types map but not in loaded decoded types map: hive::chain::witness_object::witness_schedule_type\n";

    BOOST_CHECK_EQUAL(response.second, response_pattern);
    }

    {
      // here we have more in loaded, so only warning should be logged.
    const std::string wrong_json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"size_of\":4,\"align_of\":4,\"checksum\":\"cd1883f4c4665b69da64199ce965393405513f21\",\"reflected\":false},"
      "{\"name\":\"fc::erpair<unsigned long, unsigned long>\",\"size_of\":16,\"align_of\":8,\"checksum\":\"00b25a6ab8226db3a31e2582dc70e0b8f508ba21\",\"reflected\":false},"
      "{\"name\":\"fc::time_point_sec\",\"size_of\":4,\"align_of\":4,\"checksum\":\"caf66a3ac4e50b6f285ada8954de203a54ac98cf\",\"reflected\":false},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"size_of\":32,\"align_of\":8,\"checksum\":\"4a7b6e131317bdbf49e169e959f913c5e837fdaa\",\"reflected\":true,\"members\":["
        "{\"type\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"name\":\"id\",\"offset\":0},"
        "{\"type\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"name\":\"account\",\"offset\":8},"
        "{\"type\":\"fc::time_point_sec\",\"name\":\"effective_date\",\"offset\":24}]},"
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"checksum\":\"8826d3384e563df375fae0b2e00e23d61dee90d8\",\"reflected\":true,\"enum_values\":["
        "[\"elected\",0],[\"timeshare\",1],[\"miner\",2],[\"none\",3]]},"
      "{\"name\":\"hive::protocol::fixed_string_impl<fc::erpair<unsigned long, unsigned long> >\",\"size_of\":16,\"align_of\":8,\"checksum\":\"e7a2f4780f492fef01378693217d9e7358757dcd\",\"reflected\":false},"
      "{\"size_of\":4,\"align_of\":4,\"name\":\"hive::protocol::votable_asset_info_v1\",\"checksum\":\"54476168fefcb79dfec29bf9ac036acaf11f0a92\",\"reflected\":false}"
      "]";

    const auto response = dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(wrong_json_pattern);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::mismatch_log_warning);

    const std::string response_pattern =
    "Amount of decoded types differs from amount of loaded decoded types. Current amount of decoded types: 6, loaded amount of decoded types: 7\n"
    "Type is in loaded decoded types map but not in current decoded types map: hive::protocol::votable_asset_info_v1\n";

    BOOST_CHECK_EQUAL(response.second, response_pattern);
  }

  {
    // 7. Pass wrong json or something else than json. Exception should be thrown.
    BOOST_CHECK_THROW(dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data("asdf"), fc::parse_error_exception);
    BOOST_CHECK_THROW(dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(""), fc::invalid_arg_exception);
  }
  {
    // 8. Serialization descriptors json - reflected types and leaf types are described, by canonical names and without layout.
    const std::string current_serialized_types_data_in_json = dtds.generate_serialized_types_data_json_string();
    const std::string json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
      "{\"name\":\"fc::time_point_sec\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"kind\":\"struct\",\"entries\":["
        "{\"name\":\"id\",\"value\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\"},"
        "{\"name\":\"account\",\"value\":\"hive::protocol::fixed_string<16>\"},"
        "{\"name\":\"effective_date\",\"value\":\"fc::time_point_sec\"}]},"
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"kind\":\"enum\",\"entries\":["
        "{\"name\":\"elected\",\"value\":\"0\"},{\"name\":\"timeshare\",\"value\":\"1\"},{\"name\":\"miner\",\"value\":\"2\"},{\"name\":\"none\",\"value\":\"3\"}]},"
      "{\"name\":\"hive::protocol::fixed_string<16>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"string\"},{\"name\":\"max_length\",\"value\":\"16\"}]}"
      "]";

    BOOST_CHECK_EQUAL(current_serialized_types_data_in_json, json_pattern);
    const auto response = dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(current_serialized_types_data_in_json);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::state_definitions_matches);
    BOOST_CHECK(response.second.empty());
  }
  {
    // 9. Serialization descriptors json with a retyped member and an extra type - error names the type and its first differing member.
    const std::string wrong_json_pattern = "["
      "{\"name\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
      "{\"name\":\"fc::time_point_sec\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
      "{\"name\":\"hive::chain::decline_voting_rights_request_object\",\"kind\":\"struct\",\"entries\":["
        "{\"name\":\"id\",\"value\":\"chainbase::oid<hive::chain::decline_voting_rights_request_object>\"},"
        "{\"name\":\"account\",\"value\":\"hive::protocol::fixed_string<16>\"},"
        "{\"name\":\"effective_date\",\"value\":\"uint32_t\"}]},"
      "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"kind\":\"enum\",\"entries\":["
        "{\"name\":\"elected\",\"value\":\"0\"},{\"name\":\"timeshare\",\"value\":\"1\"},{\"name\":\"miner\",\"value\":\"2\"},{\"name\":\"none\",\"value\":\"3\"}]},"
      "{\"name\":\"hive::protocol::fixed_string<16>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"string\"},{\"name\":\"max_length\",\"value\":\"16\"}]},"
      "{\"name\":\"hive::protocol::votable_asset_info_v1\",\"kind\":\"struct\",\"entries\":[]}"
      "]";
    const auto response = dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(wrong_json_pattern);
    BOOST_CHECK(response.first == hive::chain::util::state_definitions_verification_result::mismatch_throw_error);

    const std::string response_pattern =
    "Type: hive::chain::decline_voting_rights_request_object is serialized differently - struct entry #2 is `effective_date: fc::time_point_sec' in current version, but `effective_date: uint32_t' in loaded data.\n"
    "Type is in loaded serialized types map but not in current serialized types map: hive::protocol::votable_asset_info_v1\n";
    BOOST_CHECK_EQUAL(response.second, response_pattern);
  }
  {
    // 10. Wrong serialization descriptors json.
    BOOST_CHECK_THROW(dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data("asdf"), fc::parse_error_exception);
    BOOST_CHECK_THROW(dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(""), fc::invalid_arg_exception);
    BOOST_CHECK_THROW(dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data("[{\"name\":\"zxcv\",\"entries\":[]}]"), fc::invalid_arg_exception);
  }
}

BOOST_AUTO_TEST_CASE( canonical_type_names )
{
  using hive::chain::util::canonical_type_name;
  using shm_allocator = boost::interprocess::allocator<uint32_t, boost::interprocess::managed_mapped_file::segment_manager>;

  BOOST_CHECK_EQUAL( canonical_type_name<long>(), canonical_type_name<long long>() );
  BOOST_CHECK_EQUAL( canonical_type_name<int64_t>(), "int64_t" );
  BOOST_CHECK_EQUAL( canonical_type_name<unsigned char>(), "uint8_t" );
  BOOST_CHECK_EQUAL( canonical_type_name<fc::uint128_t>(), "uint128_t" );
  BOOST_CHECK_EQUAL( canonical_type_name<hive::protocol::share_type>(), "fc::safe<int64_t>" );
  BOOST_CHECK_EQUAL( canonical_type_name<std::string>(), "std::basic_string<char>" );
  BOOST_CHECK_EQUAL( canonical_type_name<boost::container::deque<uint32_t>>(), "boost::container::deque<uint32_t>" );
  BOOST_CHECK_EQUAL( (canonical_type_name<boost::container::deque<uint32_t, shm_allocator>>()), "boost::container::deque<uint32_t>" );
  BOOST_CHECK_EQUAL( canonical_type_name<chainbase::t_deque<uint32_t>>(), "boost::container::deque<uint32_t>" );
  BOOST_CHECK_EQUAL( (canonical_type_name<std::pair<long, chainbase::t_vector<uint32_t>>>()), "std::pair<int64_t, boost::container::vector<uint32_t>>" );
  /* Allocator argument of other templates is skipped too. */
  BOOST_CHECK_EQUAL( canonical_type_name<serialization_test::holder<shm_allocator>>(), "serialization_test::holder<>" );
  /* Value template arguments in decimal, without literal suffixes. */
  BOOST_CHECK_EQUAL( canonical_type_name<hive::chain::HBD_balance>(), "hive::chain::tiny_balance<" + std::to_string( HIVE_ASSET_NUM_HBD ) + ">" );
  BOOST_CHECK_EQUAL( (canonical_type_name<fc::array<char, 33>>()), "fc::array<char, 33>" );
}

BOOST_AUTO_TEST_CASE( serialization_descriptor_ignores_memory_layout )
{
  /* The same type in two builds whose container differs only in allocator (and so in sizeof) - like boost::container::deque in different Boost versions. */
  using shm_allocator = boost::interprocess::allocator<uint32_t, boost::interprocess::managed_mapped_file::segment_manager>;
  using heap_holder = serialization_test::holder<boost::container::deque<uint32_t>>;
  using shm_holder = serialization_test::holder<boost::container::deque<uint32_t, shm_allocator>>;

  hive::chain::util::decoded_types_data_storage heap_dtds;
  heap_dtds.register_new_type<heap_holder>();
  hive::chain::util::decoded_types_data_storage shm_dtds;
  shm_dtds.register_new_type<shm_holder>();

  /* Memory layout differs ... */
  const auto layout_response = heap_dtds.check_if_decoded_types_data_json_matches_with_current_decoded_data(shm_dtds.generate_decoded_types_data_json_string());
  BOOST_CHECK(layout_response.first == hive::chain::util::state_definitions_verification_result::mismatch_throw_error);

  /* ... but serialization is the same. */
  BOOST_CHECK_EQUAL( heap_dtds.generate_serialized_types_data_json_string(), shm_dtds.generate_serialized_types_data_json_string() );
  const auto serialization_response = heap_dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(shm_dtds.generate_serialized_types_data_json_string());
  BOOST_CHECK(serialization_response.first == hive::chain::util::state_definitions_verification_result::state_definitions_matches);
  BOOST_CHECK(serialization_response.second.empty());

  const hive::chain::util::serialized_type_data& serialized_holder = shm_dtds.get_serialized_type_data<shm_holder>();
  BOOST_CHECK_EQUAL( serialized_holder.name, "serialization_test::holder<boost::container::deque<uint32_t>>" );
  const hive::chain::util::serialized_type_data::entries_vector_t serialized_holder_pattern{{"items", "boost::container::deque<uint32_t>"}, {"count", "uint64_t"}};
  BOOST_CHECK( serialized_holder.entries == serialized_holder_pattern );
}

BOOST_AUTO_TEST_CASE( serialization_descriptor_detects_format_changes )
{
  using namespace serialization_test;
  using hive::chain::util::state_definitions_verification_result;

  hive::chain::util::decoded_types_data_storage dtds;
  dtds.register_new_type<v1::record>();

  {
    const auto response = dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(serialized_data_json_as_v1<v1::record>("v1"));
    BOOST_CHECK(response.first == state_definitions_verification_result::state_definitions_matches);
  }

  const auto check_refused = [&dtds](const std::string& loaded_json, const std::string& expected_detail)
  {
    const auto response = dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(loaded_json);
    BOOST_CHECK(response.first == state_definitions_verification_result::mismatch_throw_error);
    BOOST_CHECK_MESSAGE(response.second.find(expected_detail) != std::string::npos, "Details: " << response.second << " do not contain: " << expected_detail);
  };

  check_refused(serialized_data_json_as_v1<added::record>("added"),
    "Type: serialization_test::v1::record is serialized differently - struct entry #4 is nothing in current version, but `extra: uint8_t' in loaded data.");
  check_refused(serialized_data_json_as_v1<removed::record>("removed"),
    "Type: serialization_test::v1::record is serialized differently - struct entry #1 is `amount: uint64_t' in current version, but `k: serialization_test::v1::kind' in loaded data.");
  check_refused(serialized_data_json_as_v1<reordered::record>("reordered"),
    "Type: serialization_test::v1::record is serialized differently - struct entry #0 is `id: uint32_t' in current version, but `amount: uint64_t' in loaded data.");
  check_refused(serialized_data_json_as_v1<retyped::record>("retyped"),
    "Type: serialization_test::v1::record is serialized differently - struct entry #1 is `amount: uint64_t' in current version, but `amount: uint32_t' in loaded data.");
  check_refused(serialized_data_json_as_v1<renumbered::record>("renumbered"),
    "Type: serialization_test::v1::kind is serialized differently - enum entry #0 is `first: 0' in current version, but `first: 1' in loaded data.");
  check_refused(serialized_data_json_as_v1<variant_reordered::record>("variant_reordered"),
    "Type: serialization_test::v1::record is serialized differently - struct entry #3 is `payload: fc::static_variant<serialization_test::alt_a, serialization_test::alt_b>' in current version, "
    "but `payload: fc::static_variant<serialization_test::alt_b, serialization_test::alt_a>' in loaded data.");
}

BOOST_AUTO_TEST_CASE( serialization_descriptor_detects_id_width_change )
{
  using namespace serialization_test;
  using namespace hive::chain::util;

  /* chainbase::oid is described like its models below. */
  static_assert( std::is_base_of_v<canonical_names::object_id_encoding<chainbase::oid<hive::chain::account_object>>,
                                   canonical_names::leaf_encoding<chainbase::oid<hive::chain::account_object>>> );
  const serialized_type_data::entries_vector_t oid_encoding{{"encoding", "uint32_t"}};
  BOOST_CHECK( canonical_names::leaf_encoding<chainbase::oid<hive::chain::account_object>>::encoding() == oid_encoding );

  decoded_types_data_storage dtds;
  dtds.register_new_type<v1::identified>();
  BOOST_CHECK( dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(serialized_data_json_as_v1<v1::identified>("v1")).first ==
               state_definitions_verification_result::state_definitions_matches );

  const auto response = dtds.check_if_serialized_types_data_json_matches_with_current_serialized_data(serialized_data_json_as_v1<wide_id::identified>("wide_id"));
  BOOST_CHECK( response.first == state_definitions_verification_result::mismatch_throw_error );
  BOOST_CHECK_EQUAL( response.second,
    "Type: serialization_test::v1::oid<serialization_test::v1::identified> is serialized differently - leaf entry #0 is `encoding: uint32_t' in current version, "
    "but `encoding: uint64_t' in loaded data.\n" );
}

BOOST_AUTO_TEST_CASE( leaf_encodings_match_packed_size )
{
  using namespace serialization_test;

  check_leaf_encoding_matches_packed_size( chainbase::oid<hive::chain::account_object>( 0 ) );
  check_leaf_encoding_matches_packed_size( chainbase::oid_ref<hive::chain::account_object>() );
  check_leaf_encoding_matches_packed_size( fc::time_point_sec() );
  check_leaf_encoding_matches_packed_size( fc::sha256() );
  check_leaf_encoding_matches_packed_size( fc::ripemd160() );
  check_leaf_encoding_matches_packed_size( hive::protocol::fixed_string<16>( std::string( 16, 'x' ) ) );
  check_leaf_encoding_matches_packed_size( hive::protocol::fixed_string<24>( std::string( 24, 'x' ) ) );
  check_leaf_encoding_matches_packed_size( hive::protocol::fixed_string<32>( std::string( 32, 'x' ) ) );
}

BOOST_AUTO_TEST_CASE( serialization_descriptor_golden )
{
  using namespace hive::chain;

  util::decoded_types_data_storage dtds;
  dtds.register_new_type<feed_history_object>();
  dtds.register_new_type<witness_object>();
  dtds.register_new_type<fc::sha256>();
  dtds.register_new_type<hive::protocol::future_extensions>();

  const std::vector<util::serialized_type_data> descriptors{
    dtds.get_serialized_type_data<feed_history_object>(),
    dtds.get_serialized_type_data<chainbase::oid<feed_history_object>>(),
    dtds.get_serialized_type_data<hive::protocol::HBD_price>(),
    dtds.get_serialized_type_data<hive::protocol::HBD_asset>(),
    dtds.get_serialized_type_data<hive::protocol::share_type>(),
    dtds.get_serialized_type_data<feed_history_object::t_price_history>(),
    dtds.get_serialized_type_data<witness_object::witness_schedule_type>(),
    dtds.get_serialized_type_data<fc::sha256>(),
    dtds.get_serialized_type_data<hive::protocol::fixed_string<16>>(),
    dtds.get_serialized_type_data<fc::time_point_sec>(),
    dtds.get_serialized_type_data<hive::protocol::future_extensions>() };

  const std::string golden =
    "["
    "{\"name\":\"hive::chain::feed_history_object\",\"kind\":\"struct\",\"entries\":[{\"name\":\"id\",\"value\":\"chainbase::oid<hive::chain::feed_history_object>\"},{\"name\":\"current_median_history\",\"value\":\"hive::protocol::tiny_price<3200000003, 3200000035>\"},{\"name\":\"market_median_history\",\"value\":\"hive::protocol::tiny_price<3200000003, 3200000035>\"},{\"name\":\"current_min_history\",\"value\":\"hive::protocol::tiny_price<3200000003, 3200000035>\"},{\"name\":\"current_max_history\",\"value\":\"hive::protocol::tiny_price<3200000003, 3200000035>\"},{\"name\":\"price_history\",\"value\":\"boost::container::deque<hive::protocol::tiny_price<3200000003, 3200000035>>\"}]},"
    "{\"name\":\"chainbase::oid<hive::chain::feed_history_object>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
    "{\"name\":\"hive::protocol::tiny_price<3200000003, 3200000035>\",\"kind\":\"struct\",\"entries\":[{\"name\":\"base\",\"value\":\"hive::protocol::tiny_asset<3200000003>\"},{\"name\":\"quote\",\"value\":\"hive::protocol::tiny_asset<3200000035>\"}]},"
    "{\"name\":\"hive::protocol::tiny_asset<3200000003>\",\"kind\":\"struct\",\"entries\":[{\"name\":\"amount\",\"value\":\"fc::safe<int64_t>\"}]},"
    "{\"name\":\"fc::safe<int64_t>\",\"kind\":\"struct\",\"entries\":[{\"name\":\"value\",\"value\":\"int64_t\"}]},"
    "{\"name\":\"boost::container::deque<hive::protocol::tiny_price<3200000003, 3200000035>>\",\"kind\":\"container\",\"entries\":[{\"name\":\"container\",\"value\":\"boost::container::deque\"},{\"name\":\"element\",\"value\":\"hive::protocol::tiny_price<3200000003, 3200000035>\"}]},"
    "{\"name\":\"hive::chain::witness_object::witness_schedule_type\",\"kind\":\"enum\",\"entries\":[{\"name\":\"elected\",\"value\":\"0\"},{\"name\":\"timeshare\",\"value\":\"1\"},{\"name\":\"miner\",\"value\":\"2\"},{\"name\":\"none\",\"value\":\"3\"}]},"
    "{\"name\":\"fc::sha256\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"bytes\"},{\"name\":\"size\",\"value\":\"32\"}]},"
    "{\"name\":\"hive::protocol::fixed_string<16>\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"string\"},{\"name\":\"max_length\",\"value\":\"16\"}]},"
    "{\"name\":\"fc::time_point_sec\",\"kind\":\"leaf\",\"entries\":[{\"name\":\"encoding\",\"value\":\"uint32_t\"}]},"
    "{\"name\":\"fc::static_variant<hive::void_t>\",\"kind\":\"static_variant\",\"entries\":[{\"name\":\"0\",\"value\":\"hive::void_t\"}]}"
    "]";
  BOOST_CHECK_EQUAL( fc::json::to_string( descriptors ), golden );

  /*
    Changed descriptor generation needs a new golden value and, with it, a new entry here, whose version STATE_SERIALIZATION_DESCRIPTOR_VERSION is set to.
    Existing entries are never changed.
  */
  const std::vector<std::pair<uint32_t, std::string>> descriptor_versions{
    { 1, "5e5712f82636d7fd91b4d7c11459945f5e27d52b" } };
  BOOST_CHECK_EQUAL( util::STATE_SERIALIZATION_DESCRIPTOR_VERSION, descriptor_versions.back().first );
  BOOST_CHECK_EQUAL( util::calculate_checksum_from_string( golden ), descriptor_versions.back().second );
}

BOOST_AUTO_TEST_CASE( additional_allocations )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: additional_allocations" );

    set_price_feed( HBD_price( 1000, 1000 ) );
    generate_block();

    auto get_all_dynamic_alloc = [this]() -> size_t
    {
      size_t result = 0;
      const auto& abstract_index_cntr = db->get_abstract_index_cntr();
      for( const auto* idx : abstract_index_cntr )
        result += idx->get_statistics()._item_additional_allocation;
      return result;
    };

    auto& accountIdx = db->get_mutable_index<account_index>();
    const size_t initial_account_allocations = accountIdx.get_item_additional_allocation();
    const size_t all_initial_allocations = get_all_dynamic_alloc();

    ACTOR( NO_VESTING,  alice );
    generate_block();
    ISSUE_FUNDS( "alice", HIVE_asset( 100'000'000 ) );
    BOOST_REQUIRE_EQUAL( accountIdx.get_item_additional_allocation(), initial_account_allocations );
    size_t all_allocations = get_all_dynamic_alloc();
    BOOST_REQUIRE_GT( all_allocations, all_initial_allocations );

    vest( "alice", "alice", HIVE_asset( 100'000 ), alice_private_key );
    generate_block();
    BOOST_REQUIRE_GT( accountIdx.get_item_additional_allocation(), initial_account_allocations );
    {
      size_t current_allocations = get_all_dynamic_alloc();
      BOOST_REQUIRE_GT( current_allocations, all_allocations );
      all_allocations = current_allocations;
    }

    // wait one schedule for all above operations to become irreversible - AH volatile operation objects should be removed
    generate_blocks( 21 );
    {
      size_t current_allocations = get_all_dynamic_alloc();
      BOOST_REQUIRE_LT( current_allocations, all_allocations );
    }

    accountIdx.clear();
    BOOST_REQUIRE_EQUAL( accountIdx.get_item_additional_allocation(), 0 );
  }
  FC_LOG_AND_RETHROW()
}

template <typename T>
std::string_view get_decoded_type_checksum(hive::chain::util::decoded_types_data_storage& dtds)
{
  dtds.register_new_type<T>();
  return dtds.get_decoded_type_checksum<T>();
}

BOOST_AUTO_TEST_CASE( chain_object_checksum )
{
  hive::chain::util::decoded_types_data_storage dtds;

  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::account_object>(dtds), "68bef721194d58112110fba1b848ee7fdae451e7" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::account_authority_object>(dtds), "e492c85b420461ce856b14b80edb3649e4996d86" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::vesting_delegation_object>(dtds), "2c140c595e4a83e6aab21cb3090816206b07a5ad" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::vesting_delegation_expiration_object>(dtds), "cf8a309d076970b83c8e7ada88b01277a43dc726" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::owner_authority_history_object>(dtds), "9d53248dc82b3a48870f9f56ebe18a1d3a9a7766" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::account_recovery_request_object>(dtds), "3c0ee4d502e5b6e159604d27bc2998a1dd3cfd8c" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::change_recovery_account_request_object>(dtds), "51e50e11178290aef19a31198aad19666816be95" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::block_summary_object>(dtds), "3cc7972eb68a12601572061ea88df76770575238" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::comment_object>(dtds), "705a6ee8b2cb1412a29b1ef317e80700b4c7f8b4" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::comment_cashout_ex_object>(dtds), "20fb8b1b3f2a3e8f421ee9b2f4e71cfaa78215b9" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::comment_vote_object>(dtds), "c8ab08826133351fa239da42b318013351823342" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::proposal_object>(dtds), "271d1069441c109c3232723ffc2df5529f6ca8ff" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::proposal_vote_object>(dtds), "051b5701bcff97241e81b5c5b2b0218fcac6430d" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::hardfork_property_object>(dtds), "4ecdccee8197fee89331b329ee3f79f143299fea" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::convert_request_object>(dtds), "e11f8b8a97c6fa8331d80b239191a6f63f090d0e" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::collateralized_convert_request_object>(dtds), "f744ead843c2ff616d121097d4c56581d0a91ca4" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::escrow_object>(dtds), "b05c6649d3a19c9b1fab77dddcca61cd387b1c17" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::savings_withdraw_object>(dtds), "91c5c80def34fd1884a740a509b09285637ac3cf" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::liquidity_reward_balance_object>(dtds), "3690a7914aba1105d390489d52328478445a0d29" );
#if BOOST_VERSION >= 109000 // boost::container::deque layout shrank between 1.88 and 1.90
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::feed_history_object>(dtds), "d52b9913bf81f7b4120a34abc6d546505d8d01eb" );
#else
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::feed_history_object>(dtds), "23f964e467b527855279ab546dd6281ff07fee68" );
#endif
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::limit_order_object>(dtds), "a69d25782e9eca8afd52a893b60ca4fba94ee73a" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::withdraw_vesting_route_object>(dtds), "b70b71dab160c4a5fc2f7f896ec85e22e183cce6" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::decline_voting_rights_request_object>(dtds), "4a7b6e131317bdbf49e169e959f913c5e837fdaa" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::reward_fund_object>(dtds), "b0a2329385135b40f6e71fda0e741f21c9562218" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::recurrent_transfer_object>(dtds), "d3196040e50d8e61e8efff85623030d985f6e6f2" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::transaction_object>(dtds), "e731dc38c978db7dc455b5d7b58680534ece0d98" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::witness_vote_object>(dtds), "3e0889f0fb4a54d281437774045bc9344680bc11" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::witness_schedule_object>(dtds), "7704c7f4ea92524366e85e1a398d19fe470fecde" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::witness_object>(dtds), "c29072412cd764f9ef6f6743a94da31e413e5367" );

  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::rc_resource_param_object>(dtds), "2b3f6a9591921bd096abd944cbd69a4bb651031f" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::rc_pool_object>(dtds), "4c8c3f7ac723bbc93053bbbc56cca22e6b4febad" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::rc_direct_delegation_object>(dtds), "f0d4bea1fb7a0120c38300e47487328c301aec50" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::rc_usage_bucket_object>(dtds), "64fed99b3018ca29394f48592aec3a0a2a04ff28" );

  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::comment_cashout_object>(dtds), "38b356fdf295b2a709ac9d77b94fbe0fcd3c9267" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::dynamic_global_property_object>(dtds), "4f0a890f53fd55b8ae173cfa9e23fea4e54b2453" );
  BOOST_CHECK_EQUAL( get_decoded_type_checksum<hive::chain::rc_stats_object>(dtds), "5ecebd9e709ff9f511dc2600e72c071e022223ca" );

}

void check_hive_assert( bool value )
{
  HIVE_FINALIZABLE_ASSERT( value, tx_missing_active_auth, "assert" );
}

void check_exception( bool value )
{
  if( not value )
    throw std::exception();
}

BOOST_AUTO_TEST_CASE( authorization_speed )
{
  /*
  This test does not test anything, but reports execution time of verify_authority.
  Situations when verify_authority throws are about 100 times slower than when it passes
  correctly. Part of it is due to speed of exceptions, formatting exception takes a lot
  of time as well and it is most likely main source of the problem. Slowdown is way too big,
  so at some point we might want to address that.
  has_authorization is a version of verify_authority that returns false instead of throwing.
  It is almost as fast in invalid case as in valid one (invalid falls back to check owner as well).
  */
  const int ITERATIONS = 200000;
  fc::time_point time;
  int counter = 0;
  flat_set<public_key_type> valid_key, invalid_key, no_key;
  valid_key.insert( init_account_pub_key );
  invalid_key.insert( fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "not used key" ) ) ).get_public_key() );
  fc::enable_record_assert_trip = false;

  ilog( "verify_authority valid key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    try
    {
      database_authority_getter authority_getters( *db );

      required_authorities_type required_authorities;
      required_authorities.required_active.insert( "initminer" );

      hive::protocol::verify_authority(
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
        required_authorities, valid_key, authority_getters );
      ++counter;
    }
    catch( ... )
    {
      counter = 0;
    }
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "verify_authority valid key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "verify_authority invalid key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    try
    {
      database_authority_getter authority_getters( *db );

      required_authorities_type required_authorities;
      required_authorities.required_active.insert( "initminer" );

      hive::protocol::verify_authority(
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
        required_authorities, invalid_key, authority_getters );
      counter = 0;
    }
    catch( ... )
    {
      ++counter;
    }
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "verify_authority invalid key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "verify_authority no key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    try
    {
      database_authority_getter authority_getters( *db );

      required_authorities_type required_authorities;
      required_authorities.required_active.insert( "initminer" );

      hive::protocol::verify_authority(
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
        db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
        required_authorities, no_key, authority_getters );
      counter = 0;
    }
    catch( ... )
    {
      ++counter;
    }
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "verify_authority no key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "has_authorization valid key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    database_authority_getter authority_getters( *db );

    required_authorities_type required_authorities;
    required_authorities.required_active.insert( "initminer" );

    bool ok = hive::protocol::has_authorization(
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
      required_authorities, valid_key, authority_getters );
    if( ok )
      ++counter;
    else
      counter = 0;
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "has_authorization valid key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "has_authorization invalid key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    database_authority_getter authority_getters( *db );

    required_authorities_type required_authorities;
    required_authorities.required_active.insert( "initminer" );

    bool ok = hive::protocol::has_authorization(
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
      required_authorities, invalid_key, authority_getters );
    if( ok )
      counter = 0;
    else
      ++counter;
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "has_authorization invalid key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "has_authorization no key start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    database_authority_getter authority_getters( *db );

    required_authorities_type required_authorities;
    required_authorities.required_active.insert( "initminer" );

    bool ok = hive::protocol::has_authorization(
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
      db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
    required_authorities, no_key, authority_getters );
    if( ok )
      counter = 0;
    else
      ++counter;
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "has_authorization no key end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "HIVE_ASSERT start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    try
    {
      check_hive_assert( false );
      counter = 0;
    }
    catch( ... )
    {
      ++counter;
    }
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "HIVE_ASSERT end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );

  ilog( "regular exception start" );
  time = fc::time_point::now();
  counter = 0;
  for( int i = 0; i < ITERATIONS; ++i )
  {
    try
    {
      check_exception( false );
      counter = 0;
    }
    catch( ... )
    {
      ++counter;
    }
  }
  BOOST_REQUIRE_EQUAL( counter, ITERATIONS );
  ilog( "regular exception end after ${t}us", ( "t", ( fc::time_point::now() - time ).count() ) );
}

BOOST_AUTO_TEST_CASE( authorization_redirections )
{
  BOOST_REQUIRE( db->has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ) );

  auto fee = db->get_witness_schedule_object().median_props.account_creation_fee;
  auto keygen = [&]( const account_name_type& name, authority::classification role )
  {
    return generate_private_key( std::string( name ) +
      fc::reflector< authority::classification >::to_string( role ) ).get_public_key();
  };
  auto create_account = [&]( const account_name_type& name, const authority& owner,
    const authority& active, const authority& posting )
  {
    account_create_operation op;
    op.new_account_name = name;
    op.creator = HIVE_INIT_MINER_NAME;
    op.fee = fee.to_asset();
    op.owner = owner;
    op.active = active;
    op.posting = posting;
    push_transaction( op, init_account_priv_key );
  };
#define CREATE_ACCOUNT( name ) \
  create_account( BOOST_PP_STRINGIZE( name ), \
    authority( 1, keygen( BOOST_PP_STRINGIZE( name ), authority::owner ), 1 ), \
    authority( 1, keygen( BOOST_PP_STRINGIZE( name ), authority::active ), 1 ), \
    authority( 1, keygen( BOOST_PP_STRINGIZE( name ), authority::posting ), 1 ) )

  CREATE_ACCOUNT( bob );
  CREATE_ACCOUNT( carol );
  CREATE_ACCOUNT( dan );
  create_account( "alice",
    authority( 1, keygen( "alice", authority::owner ), 1, "dan", 1 ),
    authority( 1, keygen( "alice", authority::active ), 1 , "carol", 1 ),
    authority( 1, keygen( "alice", authority::posting ), 1, "bob", 1 ) );

  generate_block();

  const auto& alice_auth = db->get< account_authority_object, by_account >( "alice" );
  const auto& bob_auth = db->get< account_authority_object, by_account >( "bob" );
  const auto& carol_auth = db->get< account_authority_object, by_account >( "carol" );
  const auto& dan_auth = db->get< account_authority_object, by_account >( "dan" );

  // alice has her own keys for each role, but she also redirects to bob for posting,
  // carol for active and dan for owner

  database_authority_getter authority_getters( *db );

  required_authorities_type required_authorities;

  auto has_authorization = [&]( const fc::flat_set< public_key_type >& keys, bool expected )
  {
    bool result = hive::protocol::has_authorization( true, false, // enforce no redundancy, since test should have none
      required_authorities, keys, authority_getters );
    BOOST_CHECK_EQUAL( result, expected );
    return result ? "true" : "false";
  };

  auto check_authorizations = [&]( std::array<bool,12> expected )
  {
    ilog( "alice_posting_key: ${x}", ( "x", has_authorization( { alice_auth.get_posting().key_auths.begin()->first }, expected[0] ) ) );
    ilog( "alice_active_key: ${x}", ( "x", has_authorization( { alice_auth.get_active().key_auths.begin()->first }, expected[1] ) ) );
    ilog( "alice_owner_key: ${x}", ( "x", has_authorization( { alice_auth.get_owner().key_auths.begin()->first }, expected[2] ) ) );
    ilog( "bob is redirected to from alice posting role" );
    ilog( "bob_posting_key: ${x}", ( "x", has_authorization( { bob_auth.get_posting().key_auths.begin()->first }, expected[3] ) ) );
    ilog( "bob_active_key: ${x}", ( "x", has_authorization( { bob_auth.get_active().key_auths.begin()->first }, expected[4] ) ) );
    ilog( "bob_owner_key: ${x}", ( "x", has_authorization( { bob_auth.get_owner().key_auths.begin()->first }, expected[5] ) ) );
    ilog( "carol is redirected to from alice active role" );
    ilog( "carol_posting_key: ${x}", ( "x", has_authorization( { carol_auth.get_posting().key_auths.begin()->first }, expected[6] ) ) );
    ilog( "carol_active_key: ${x}", ( "x", has_authorization( { carol_auth.get_active().key_auths.begin()->first }, expected[7] ) ) );
    ilog( "carol_owner_key: ${x}", ( "x", has_authorization( { carol_auth.get_owner().key_auths.begin()->first }, expected[8] ) ) );
    ilog( "dan is redirected to from alice owner role" );
    ilog( "dan_posting_key: ${x}", ( "x", has_authorization( { dan_auth.get_posting().key_auths.begin()->first }, expected[9] ) ) );
    ilog( "dan_active_key: ${x}", ( "x", has_authorization( { dan_auth.get_active().key_auths.begin()->first }, expected[10] ) ) );
    ilog( "dan_owner_key: ${x}", ( "x", has_authorization( { dan_auth.get_owner().key_auths.begin()->first }, expected[11] ) ) );
  };

  ilog( "" );
  ilog( "check authorization when alice@posting is required" );
  required_authorities.required_posting.insert( "alice" );
  check_authorizations({1,0,0, 1,0,0, 0,0,0, 0,0,0});
  required_authorities.required_posting.clear();
  ilog( "" );
  ilog( "check authorization when alice@active is required" );
  required_authorities.required_active.insert( "alice" );
  check_authorizations({0,1,0, 0,0,0, 0,1,0, 0,0,0});
  required_authorities.required_active.clear();
  ilog( "" );
  ilog( "check authorization when alice@owner is required" );
  required_authorities.required_owner.insert( "alice" );
  check_authorizations({0,0,1, 0,0,0, 0,0,0, 0,1,0});
  required_authorities.required_owner.clear();

  create_account( "alice.pay",
    authority( 1, "alice", 1 ),
    authority( 1, "alice", 1 ),
    authority( 1, "alice", 1 ) );

  ilog( "" );
  ilog( "check authorization when alice.pay@posting and alice.pay@active is required" );
  // bob is trying to precede transfer from alice.pay that he cannot authorize with comment from
  // alice.pay that he can authorize through alice in hope that approval from posting will suffice
  // for active authority
  required_authorities.required_posting.insert( "alice.pay" );
  required_authorities.required_active.insert( "alice.pay" );
  ilog( "bob_posting_key: ${x}", ( "x", has_authorization( { bob_auth.get_posting().key_auths.begin()->first }, false ) ) );
  // but the mix of posting and active is ok (since HF28) when proper authorization is given
  ilog( "bob_posting_key+carol_active_key: ${x}", ( "x", has_authorization(
    { bob_auth.get_posting().key_auths.begin()->first, carol_auth.get_active().key_auths.begin()->first }, true ) ) );
  // if alice were to sign, she has to provide both posting and active as well
  ilog( "alice_posting_key+alice_active_key: ${x}", ( "x", has_authorization(
    { alice_auth.get_posting().key_auths.begin()->first, alice_auth.get_active().key_auths.begin()->first }, true ) ) );
  required_authorities.required_posting.clear();
  required_authorities.required_active.clear();

  // also test auto detection of signatures in above situation
  {
    ilog( "" );
    ilog( "check necessary signature detection when alice.pay@posting and alice.pay@active is required" );

    signed_transaction tx;
    comment_operation comment;
    comment.author = "alice.pay";
    comment.permlink = "stealing";
    comment.parent_permlink = "stealing";
    comment.title = "stealing";
    comment.body = "got your money, haha!";
    tx.operations.emplace_back( comment );
    transfer_operation transfer;
    transfer.from = "alice.pay";
    transfer.to = "bob";
    transfer.amount = ASSET( "100000.000 TBD" );
    tx.operations.emplace_back( transfer );
    auto signature_set = tx.get_required_signatures( true, false, HIVE_CHAIN_ID,
      { bob_auth.get_posting().key_auths.begin()->first, carol_auth.get_active().key_auths.begin()->first,
      dan_auth.get_active().key_auths.begin()->first },
      authority_getters,
      HIVE_MAX_SIG_CHECK_DEPTH, HIVE_MAX_AUTHORITY_MEMBERSHIP, HIVE_MAX_SIG_CHECK_ACCOUNTS );
    BOOST_REQUIRE_EQUAL( signature_set.size(), 2 );
    BOOST_REQUIRE( signature_set.find( bob_auth.get_posting().key_auths.begin()->first ) != signature_set.end() );
    BOOST_REQUIRE( signature_set.find( carol_auth.get_active().key_auths.begin()->first ) != signature_set.end() );
  }

  ilog( "" );
  ilog( "check authorization when unknown account is required" );
  // account that is not known to authority getters is an error, not just missing authorization
  required_authorities.required_active.insert( "nobody" );
  HIVE_REQUIRE_THROW( hive::protocol::has_authorization( true, false, required_authorities,
    { alice_auth.get_active().key_auths.begin()->first }, authority_getters ), fc::assert_exception );
  required_authorities.required_active.clear();
  ilog( "check authorization when unknown witness is required" );
  // unknown witness means witness authorization is missing
  required_authorities.required_witness.insert( "alice" );
  BOOST_REQUIRE( not hive::protocol::has_authorization( true, false, required_authorities,
    { alice_auth.get_active().key_auths.begin()->first }, authority_getters ) );
  required_authorities.required_witness.clear();

#undef CREATE_ACCOUNT
}

BOOST_AUTO_TEST_CASE( get_word_list )
{
  auto word_list = hive::words::get_word_list();

  BOOST_REQUIRE( word_list != nullptr );

  BOOST_TEST_MESSAGE( hive::words::get_word_list_size() );
  BOOST_TEST_MESSAGE( word_list[0] );
  BOOST_TEST_MESSAGE( word_list[1] );
  BOOST_TEST_MESSAGE( word_list[2] );

  BOOST_CHECK_EQUAL( word_list[0], "a" );
  BOOST_CHECK_EQUAL( word_list[hive::words::get_word_list_size()-5], "zymosis" );
  BOOST_CHECK_EQUAL( word_list[hive::words::get_word_list_size()-1], "zythum" );
}

BOOST_AUTO_TEST_CASE( temp_balance_nonzero_destruction_is_bug )
{
  // When not unwinding from an exception, destroying a temp balance with non-zero amount
  // signals a coding bug (funds would be silently lost). The destructor detects this.
  BOOST_TEST_MESSAGE( "Testing: temp_balance destruction with non-zero amount signals bug" );

  // temp_tiny_balance version
  HIVE_REQUIRE_ASSERT(
    {
      temp_HIVE_balance lost_funds;
      db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
      {
        lost_funds = dgpo.issue_HIVE( HIVE_asset( 100 ) );
      } );
    },
    "this->is_empty() && \"temp_tiny_balance\""
  );
  // total supply is now invalid, losing funds is a fatal error in the code, but let's continue anyway

  // temp_balance (dynamic symbol) version
  HIVE_REQUIRE_ASSERT(
    {
      temp_balance lost_funds( HIVE_SYMBOL );
      db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
      {
        auto tmp = dgpo.issue_HIVE( HIVE_asset( 100 ) );
        lost_funds.transfer_from( tmp );
      } );
    },
    "is_empty() && \"temp_balance\""
  );

  // Verify that zero-amount temp is fine
  {
    temp_HIVE_balance no_funds_from_start, no_funds_after_burn, no_funds_after_transfer;
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      no_funds_after_burn = dgpo.issue_HIVE( HIVE_asset( 200 ) );
    } );
    no_funds_after_burn.transfer_to( no_funds_after_transfer, HIVE_asset( 100 ) );
    BOOST_REQUIRE_EQUAL( no_funds_after_burn, HIVE_asset( 100 ) ); // funds were on the balance
    BOOST_REQUIRE_EQUAL( no_funds_after_transfer, HIVE_asset( 100 ) ); // funds were on the balance
    no_funds_after_burn.transfer_from( no_funds_after_transfer );
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      dgpo.burn_HIVE( no_funds_after_burn );
    } );
    BOOST_REQUIRE_EQUAL( no_funds_after_burn, HIVE_asset( 0 ) ); // funds were removed from balance
    BOOST_REQUIRE_EQUAL( no_funds_after_transfer, HIVE_asset( 0 ) ); // funds were removed from balance
  } // No throw

  // Verify that zero-amount temp is fine (dynamic symbol version)
  {
    const auto& exchange_rate = db->get_hbd_price();
    temp_HBD_balance tmp;
    temp_balance no_funds_from_start( HBD_SYMBOL ), no_funds_after_transfer( HBD_SYMBOL ); // there is no burn for dynamic asset balance
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      tmp = dgpo.issue_HBD( HBD_asset( 100 ), exchange_rate );
      tmp.transfer_to( no_funds_after_transfer );
    } );
    BOOST_REQUIRE_EQUAL( no_funds_after_transfer, ASSET( "0.100 TBD" ) ); // funds were on the balance
    no_funds_after_transfer.transfer_to( tmp );
    BOOST_REQUIRE_EQUAL( no_funds_after_transfer, ASSET( "0.000 TBD" ) ); // funds were removed from balance
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      dgpo.burn_HBD( tmp, exchange_rate );
    } );
  } // No throw
}

BOOST_AUTO_TEST_CASE( temp_balance_nonzero_during_undo )
{
  // During undo (exception-based stack unwinding), a temp balance with non-zero amount
  // is expected - the transaction is being reverted. The destructor must NOT throw
  // a second exception (which would call std::terminate).
  BOOST_TEST_MESSAGE( "Testing: temp_balance destruction during exception unwinding (undo path)" );

  temp_HIVE_balance tmp;
  db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
  {
    tmp = dgpo.issue_HIVE( HIVE_asset( 200 ) );
  } );

  // temp_tiny_balance: exception thrown while temp has non-zero amount
  HIVE_REQUIRE_ASSERT(
    {
      temp_HIVE_balance nonempty_funds;
      nonempty_funds.transfer_from( tmp, HIVE_asset( 100 ) );
      BOOST_REQUIRE_EQUAL( nonempty_funds, HIVE_asset( 100 ) );
      FC_ASSERT( false && "simulating undo - transaction rejected" );
    },
    "false && \"simulating undo - transaction rejected\""
  );
  // If the destructor threw during unwinding, std::terminate would have been called
  // and this line would never execute. Reaching here proves correct behavior.
  // Note: normally the issue_HIVE would also be reverted, but we are in the test so
  // without full undo we actually have broken invariants now; let's continue anyway

  // temp_balance (dynamic symbol) version
  HIVE_REQUIRE_ASSERT(
    {
      temp_balance nonempty_funds( HIVE_SYMBOL );
      nonempty_funds.transfer_from( tmp );
      BOOST_REQUIRE_EQUAL( nonempty_funds, ASSET( "0.100 TESTS" ) );
      FC_ASSERT( false && "simulating undo - evaluator failure" );
    },
    "false && \"simulating undo - evaluator failure\""
  );
}

BOOST_AUTO_TEST_CASE( temp_balance_nonzero_overwrite_is_bug )
{
  // Balance objects that reside in chain objects have to allow overwriting nonzero funds
  // with move operator, because that happens naturally when undo is executed, however it is
  // not allowed for temp balances
  BOOST_TEST_MESSAGE( "Testing: temp_balance with non-zero amount overwritten signals bug" );

  // temp_tiny_balance: exception thrown while temp is overwritten while with non-zero amount
  HIVE_REQUIRE_ASSERT(
    {
      temp_HIVE_balance nonempty_funds;
      temp_HIVE_balance tmp;
      db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
      {
        tmp = dgpo.issue_HIVE( HIVE_asset( 100 ) );
      } );
      nonempty_funds.transfer_from( tmp, HIVE_asset( 80 ) );
      BOOST_REQUIRE_EQUAL( nonempty_funds, HIVE_asset( 80 ) );
      nonempty_funds = std::move( tmp ); // not allowed
    },
    "this->is_empty() && \"temp_tiny_balance move assign\""
  );
  // what just happened was a fatal error, normally it would be handled by undo, but we don't have it here;
  // let's continue anyway

  // move assign is ok as long as target balance is empty
  {
    temp_HIVE_balance empty_funds, tmp;
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      tmp = dgpo.issue_HIVE( HIVE_asset( 100 ) );
    } );
    BOOST_REQUIRE_EQUAL( empty_funds, HIVE_asset( 0 ) );
    empty_funds = std::move( tmp ); // ok
    BOOST_REQUIRE_EQUAL( empty_funds, HIVE_asset( 100 ) );
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      dgpo.burn_HIVE( empty_funds );
    } );
  }

  // temp_balance: exception thrown while temp is overwritten while with non-zero amount
  HIVE_REQUIRE_ASSERT(
    {
      temp_balance nonempty_funds( HIVE_SYMBOL );
      temp_balance tmp( HIVE_SYMBOL );
      db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
      {
        auto new_hive = dgpo.issue_HIVE( HIVE_asset( 100 ) );
        tmp.transfer_from( new_hive );
      } );
      nonempty_funds.transfer_from( tmp, ASSET( "0.080 TESTS" ) );
      BOOST_REQUIRE_EQUAL( nonempty_funds, ASSET( "0.080 TESTS" ) );
      nonempty_funds = std::move( tmp ); // not allowed
    },
    "is_empty() && \"temp_balance move assign\""
  );

  // move assign is ok as long as target balance is empty, even when assets are different
  {
    const auto& exchange_rate = db->get_hbd_price();
    temp_balance empty_funds( HIVE_SYMBOL ), tmp( HBD_SYMBOL );
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      auto new_hbd = dgpo.issue_HBD( HBD_asset( 100 ), exchange_rate );
      tmp.transfer_from( new_hbd );
    } );
    BOOST_REQUIRE_EQUAL( empty_funds, ASSET( "0.000 TESTS" ) );
    empty_funds = std::move( tmp ); // ok
    BOOST_REQUIRE_EQUAL( empty_funds, ASSET( "0.100 TBD" ) );
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      temp_HBD_balance hbd;
      hbd.transfer_from( empty_funds );
      dgpo.burn_HBD( hbd, exchange_rate );
    } );
  }
}

BOOST_AUTO_TEST_CASE( balance_transfer )
{
  BOOST_TEST_MESSAGE( "Testing: balance transfer_from/_to methods" );

  ACTORS( DEFAULT_VESTING, (alice)(bob)(carol) );
  fund( "alice", HIVE_asset( 10000 ) );
  fund( "alice", HBD_asset( 10000 ) );
  vest( "alice", HIVE_asset( 15'000 ) ); // escrow transfers are costly
  generate_block();

  escrow_transfer( "alice", "bob", "carol", HIVE_asset( 1000 ), HBD_asset( 1000 ), ASSET( "0.500 TBD" ),
    "", fc::minutes( 10 ), fc::days( 7 ), 1, alice_private_key );
  escrow_transfer( "alice", "bob", "carol", HIVE_asset( 1000 ), HBD_asset( 1000 ), ASSET( "0.500 TBD" ),
    "", fc::minutes( 10 ), fc::days( 7 ), 2, alice_private_key );
  generate_block();

  const auto* escrow1 = db->find_escrow( "alice", 1 );
  const auto* escrow2 = db->find_escrow( "alice", 2 );
  BOOST_REQUIRE_NE( escrow1, nullptr );
  BOOST_REQUIRE_NE( escrow2, nullptr );

  auto check_values = []( const escrow_object& escrow, int64_t hive, int64_t hbd, int64_t fee )
  {
    BOOST_REQUIRE_EQUAL( escrow.get_hive_balance(), HIVE_asset( hive ) );
    BOOST_REQUIRE_EQUAL( escrow.get_hbd_balance(), HBD_asset( hbd ) );
    BOOST_REQUIRE_EQUAL( escrow.get_fee(), asset( fee, HBD_SYMBOL ) );
  };

  // initial check
  check_values( *escrow1, 1000, 1000, 500 );
  check_values( *escrow2, 1000, 1000, 500 );

  // check transfer_from( matching_class, matching_asset ) - positive delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance(), HIVE_asset( 200 ) );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance(), HBD_asset( 200 ) );
        e1.access_fee().transfer_from( e2.access_fee(), ASSET( "0.200 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000 + 200, 1000 + 200, 500 + 200 );
    check_values( *escrow2, 1000 - 200, 1000 - 200, 500 - 200 );
  }
  // validate the undo works as expected
  check_values( *escrow1, 1000, 1000, 500 );
  check_values( *escrow2, 1000, 1000, 500 );
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_from( e2.access_hive_balance(), HIVE_asset( 200 ) );
      hbd.transfer_from( e2.access_hbd_balance(), HBD_asset( 200 ) );
      any.transfer_from( e2.access_fee(), ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow2, 1000 - 200, 1000 - 200, 500 - 200 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_from( hive, HIVE_asset( 200 ) );
      e1.access_hbd_balance().transfer_from( hbd, HBD_asset( 200 ) );
      e1.access_fee().transfer_from( any, ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow1, 1000 + 200, 1000 + 200, 500 + 200 );
  }

  // check transfer_from( matching_class, matching_asset ) - zero delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance(), HIVE_asset( 0 ) );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance(), HBD_asset( 0 ) );
        e1.access_fee().transfer_from( e2.access_fee(), ASSET( "0.000 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    check_values( *escrow2, 1000, 1000, 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_from( e2.access_hive_balance(), HIVE_asset( 0 ) );
      hbd.transfer_from( e2.access_hbd_balance(), HBD_asset( 0 ) );
      any.transfer_from( e2.access_fee(), ASSET( "0.000 TBD" ) );
    } );
    check_values( *escrow2, 1000, 1000, 500 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_from( hive, HIVE_asset( 0 ) );
      e1.access_hbd_balance().transfer_from( hbd, HBD_asset( 0 ) );
      e1.access_fee().transfer_from( any, ASSET( "0.000 TBD" ) );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_from( matching_class, matching_asset ) - negative delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance(), -HIVE_asset( 200 ) );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance(), -HBD_asset( 200 ) );
        e1.access_fee().transfer_from( e2.access_fee(), -ASSET( "0.200 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000 - 200, 1000 - 200, 500 - 200 );
    check_values( *escrow2, 1000 + 200, 1000 + 200, 500 + 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      e2.access_hive_balance().transfer_from( hive, -HIVE_asset( 200 ) );
      e2.access_hbd_balance().transfer_from( hbd, -HBD_asset( 200 ) );
      e2.access_fee().transfer_from( any, -ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow2, 1000 - 200, 1000 - 200, 500 - 200 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      hive.transfer_from( e1.access_hive_balance(), -HIVE_asset( 200 ) );
      hbd.transfer_from( e1.access_hbd_balance(), -HBD_asset( 200 ) );
      any.transfer_from( e1.access_fee(), -ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow1, 1000 + 200, 1000 + 200, 500 + 200 );
  }

  // check transfer_from( matching_class, matching_asset ) - balance underflow, positive delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_from( e2.access_hive_balance(), HIVE_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_from( e2.access_fee(), ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "is_valid() && source.is_valid() && \"transfer asset to balance\"" );
  }

  // check transfer_from( matching_class, matching_asset ) - balance underflow, negative delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_from( e2.access_hive_balance(), -HIVE_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_from( e2.access_fee(), -ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "is_valid() && source.is_valid() && \"transfer asset to balance\"" );
  }

  // check transfer_from( matching_class, matching_asset ) with this used as matching_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance(), e1.get_hive_balance() );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance(), e1.get_hbd_balance() );
        e1.access_fee().transfer_from( e2.access_fee(), e1.get_fee() );
      } );
    } );
    check_values( *escrow1, 1000 + 1000, 1000 + 1000, 500 + 500 );
    check_values( *escrow2, 1000 - 1000, 1000 - 1000, 500 - 500 );
  }

  // check transfer_from( matching_class, matching_asset ) with source used as matching_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance(), e2.get_hive_balance() );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance(), e2.get_hbd_balance() );
        e1.access_fee().transfer_from( e2.access_fee(), e2.get_fee() );
      } );
    } );
    check_values( *escrow1, 1000 + 1000, 1000 + 1000, 500 + 500 );
    check_values( *escrow2, 1000 - 1000, 1000 - 1000, 500 - 500 );
  }

  // check transfer_from( matching_class, matching_asset ) with all objects being the same object
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_from( e1.access_hive_balance(), e1.get_hive_balance() );
      e1.access_hbd_balance().transfer_from( e1.access_hbd_balance(), e1.get_hbd_balance() );
      e1.access_fee().transfer_from( e1.access_fee(), e1.get_fee() );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_from( matching_class )
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_from( e2.access_hive_balance() );
        e1.access_hbd_balance().transfer_from( e2.access_hbd_balance() );
        e1.access_fee().transfer_from( e2.access_fee() );
      } );
    } );
    check_values( *escrow1, 1000 + 1000, 1000 + 1000, 500 + 500 );
    check_values( *escrow2, 1000 - 1000, 1000 - 1000, 500 - 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_from( e2.access_hive_balance() );
      hbd.transfer_from( e2.access_hbd_balance() );
      any.transfer_from( e2.access_fee() );
    } );
    check_values( *escrow2, 1000 - 1000, 1000 - 1000, 500 - 500 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_from( hive );
      e1.access_hbd_balance().transfer_from( hbd );
      e1.access_fee().transfer_from( any );
    } );
    check_values( *escrow1, 1000 + 1000, 1000 + 1000, 500 + 500 );
  }

  // check transfer_from( matching_class ) with both objects being the same object
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_from( e1.access_hive_balance() );
      e1.access_hbd_balance().transfer_from( e1.access_hbd_balance() );
      e1.access_fee().transfer_from( e1.access_fee() );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_from( cross_class, cross_asset ) - positive delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_from( e2.access_fee(), ASSET( "0.200 TBD" ) );
        e1.access_fee().transfer_from( e2.access_hbd_balance(), HBD_asset( 200 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000 + 200, 500 + 200 );
    check_values( *escrow2, 1000, 1000 - 200, 500 - 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_from( e2.access_fee(), ASSET( "0.200 TBD" ) );
      any.transfer_from( e2.access_hbd_balance(), HBD_asset( 200 ) );
    } );
    check_values( *escrow2, 1000, 1000 - 200, 500 - 200 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_from( any, ASSET( "0.200 TBD" ) );
      e1.access_fee().transfer_from( hbd, HBD_asset( 200 ) );
    } );
    check_values( *escrow1, 1000, 1000 + 200, 500 + 200 );
  }

  // check transfer_from( cross_class, cross_asset ) - zero delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_from( e2.access_fee(), ASSET( "0.000 TBD" ) );
        e1.access_fee().transfer_from( e2.access_hbd_balance(), HBD_asset( 0 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    check_values( *escrow2, 1000, 1000, 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_from( e2.access_fee(), ASSET( "0.000 TBD" ) );
      any.transfer_from( e2.access_hbd_balance(), HBD_asset( 0 ) );
    } );
    check_values( *escrow2, 1000, 1000, 500 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_from( any, ASSET( "0.000 TBD" ) );
      e1.access_fee().transfer_from( hbd, HBD_asset( 0 ) );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_from( cross_class, cross_asset ) - negative delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_from( e2.access_fee(), -ASSET( "0.200 TBD" ) );
        e1.access_fee().transfer_from( e2.access_hbd_balance(), -HBD_asset( 200 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000 - 200, 500 - 200 );
    check_values( *escrow2, 1000, 1000 + 200, 500 + 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      e2.access_hbd_balance().transfer_from( any, -ASSET( "0.200 TBD" ) );
      e2.access_fee().transfer_from( hbd, -HBD_asset( 200 ) );
    } );
    check_values( *escrow2, 1000, 1000 - 200, 500 - 200 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      hbd.transfer_from( e1.access_fee(), -ASSET( "0.200 TBD" ) );
      any.transfer_from( e1.access_hbd_balance(), -HBD_asset( 200 ) );
    } );
    check_values( *escrow1, 1000, 1000 + 200, 500 + 200 );
  }

  // check transfer_from( cross_class, cross_asset ) - balance underflow, positive delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hbd_balance().transfer_from( e2.access_fee(), ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_from( e2.access_hbd_balance(), HBD_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to balance\"" );
  }

  // check transfer_from( cross_class, cross_asset ) - balance underflow, negative delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hbd_balance().transfer_from( e2.access_fee(), -ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_from( e2.access_hbd_balance(), -HBD_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to balance\"" );
  }

  // check transfer_from( cross_class, cross_asset ) - asset mismatch
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_from( e2.access_fee(), ASSET( "0.200 TBD" ) );
        } );
      } );
    }, "val.symbol.asset_num == _SYMBOL" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_from( e2.access_hive_balance(), HIVE_asset( 200 ) );
        } );
      } );
    }, "symbol == o.symbol && \"operator+=\"" );
  }

  // check transfer_from( cross_class, cross_asset ) with source used as cross_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_from( e2.access_fee(), e2.get_fee() );
        e1.access_fee().transfer_from( e2.access_hbd_balance(), e2.get_hbd_balance() );
      } );
    } );
    check_values( *escrow1, 1000, 1000 + 500, 500 + 1000 );
    check_values( *escrow2, 1000, 1000 - 1000, 500 - 500 );
  }

  // check transfer_from( cross_class )
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_from( e2.access_fee() );
        e1.access_fee().transfer_from( e2.access_hbd_balance() );
      } );
    } );
    check_values( *escrow1, 1000, 1000 + 500, 500 + 1000 );
    check_values( *escrow2, 1000, 1000 - 1000, 500 - 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_from( e2.access_fee() );
      any.transfer_from( e2.access_hbd_balance() );
    } );
    check_values( *escrow2, 1000, 1000 - 1000, 500 - 500 );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_from( any );
      e1.access_fee().transfer_from( hbd );
    } );
    check_values( *escrow1, 1000, 1000 + 1000, 500 + 500 );
  }

  // check transfer_to( matching_class, matching_asset ) - positive delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance(), HIVE_asset( 200 ) );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance(), HBD_asset( 200 ) );
        e1.access_fee().transfer_to( e2.access_fee(), ASSET( "0.200 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000 - 200, 1000 - 200, 500 - 200 );
    check_values( *escrow2, 1000 + 200, 1000 + 200, 500 + 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_to( hive, HIVE_asset( 200 ) );
      e1.access_hbd_balance().transfer_to( hbd, HBD_asset( 200 ) );
      e1.access_fee().transfer_to( any, ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow1, 1000 - 200, 1000 - 200, 500 - 200 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_to( e2.access_hive_balance(), HIVE_asset( 200 ) );
      hbd.transfer_to( e2.access_hbd_balance(), HBD_asset( 200 ) );
      any.transfer_to( e2.access_fee(), ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow2, 1000 + 200, 1000 + 200, 500 + 200 );
  }

  // check transfer_to( matching_class, matching_asset ) - zero delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance(), HIVE_asset( 0 ) );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance(), HBD_asset( 0 ) );
        e1.access_fee().transfer_to( e2.access_fee(), ASSET( "0.000 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    check_values( *escrow2, 1000, 1000, 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_to( hive, HIVE_asset( 0 ) );
      e1.access_hbd_balance().transfer_to( hbd, HBD_asset( 0 ) );
      e1.access_fee().transfer_to( any, ASSET( "0.000 TBD" ) );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_to( e2.access_hive_balance(), HIVE_asset( 0 ) );
      hbd.transfer_to( e2.access_hbd_balance(), HBD_asset( 0 ) );
      any.transfer_to( e2.access_fee(), ASSET( "0.000 TBD" ) );
    } );
    check_values( *escrow2, 1000, 1000, 500 );
  }

  // check transfer_to( matching_class, matching_asset ) - negative delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance(), -HIVE_asset( 200 ) );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance(), -HBD_asset( 200 ) );
        e1.access_fee().transfer_to( e2.access_fee(), -ASSET( "0.200 TBD" ) );
      } );
    } );
    check_values( *escrow1, 1000 + 200, 1000 + 200, 500 + 200 );
    check_values( *escrow2, 1000 - 200, 1000 - 200, 500 - 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      hive.transfer_to( e1.access_hive_balance(), -HIVE_asset( 200 ) );
      hbd.transfer_to( e1.access_hbd_balance(), -HBD_asset( 200 ) );
      any.transfer_to( e1.access_fee(), -ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow1, 1000 - 200, 1000 - 200, 500 - 200 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      e2.access_hive_balance().transfer_to( hive, -HIVE_asset( 200 ) );
      e2.access_hbd_balance().transfer_to( hbd, -HBD_asset( 200 ) );
      e2.access_fee().transfer_to( any, -ASSET( "0.200 TBD" ) );
    } );
    check_values( *escrow2, 1000 + 200, 1000 + 200, 500 + 200 );
  }

  // check transfer_to( matching_class, matching_asset ) - balance underflow, positive delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_to( e2.access_hive_balance(), HIVE_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_to( e2.access_fee(), ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "is_valid() && source.is_valid() && \"transfer asset to balance\"" );
  }

  // check transfer_to( matching_class, matching_asset ) - balance underflow, negative delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_to( e2.access_hive_balance(), -HIVE_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to tiny_balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_to( e2.access_fee(), -ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "is_valid() && source.is_valid() && \"transfer asset to balance\"" );
  }

  // check transfer_to( matching_class, matching_asset ) with this used as matching_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance(), e1.get_hive_balance() );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance(), e1.get_hbd_balance() );
        e1.access_fee().transfer_to( e2.access_fee(), e1.get_fee() );
      } );
    } );
    check_values( *escrow1, 1000 - 1000, 1000 - 1000, 500 - 500 );
    check_values( *escrow2, 1000 + 1000, 1000 + 1000, 500 + 500 );
  }

  // check transfer_to( matching_class, matching_asset ) with destination used as matching_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance(), e2.get_hive_balance() );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance(), e2.get_hbd_balance() );
        e1.access_fee().transfer_to( e2.access_fee(), e2.get_fee() );
      } );
    } );
    check_values( *escrow1, 1000 - 1000, 1000 - 1000, 500 - 500 );
    check_values( *escrow2, 1000 + 1000, 1000 + 1000, 500 + 500 );
  }

  // check transfer_to( matching_class, matching_asset ) with all objects being the same object
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_to( e1.access_hive_balance(), e1.get_hive_balance() );
      e1.access_hbd_balance().transfer_to( e1.access_hbd_balance(), e1.get_hbd_balance() );
      e1.access_fee().transfer_to( e1.access_fee(), e1.get_fee() );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_to( matching_class )
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hive_balance().transfer_to( e2.access_hive_balance() );
        e1.access_hbd_balance().transfer_to( e2.access_hbd_balance() );
        e1.access_fee().transfer_to( e2.access_fee() );
      } );
    } );
    check_values( *escrow1, 1000 - 1000, 1000 - 1000, 500 - 500 );
    check_values( *escrow2, 1000 + 1000, 1000 + 1000, 500 + 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HIVE_balance hive;
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_to( hive );
      e1.access_hbd_balance().transfer_to( hbd );
      e1.access_fee().transfer_to( any );
    } );
    check_values( *escrow1, 1000 - 1000, 1000 - 1000, 500 - 500 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hive.transfer_to( e2.access_hive_balance() );
      hbd.transfer_to( e2.access_hbd_balance() );
      any.transfer_to( e2.access_fee() );
    } );
    check_values( *escrow2, 1000 + 1000, 1000 + 1000, 500 + 500 );
  }

  // check transfer_to( matching_class ) with both objects being the same object
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hive_balance().transfer_to( e1.access_hive_balance() );
      e1.access_hbd_balance().transfer_to( e1.access_hbd_balance() );
      e1.access_fee().transfer_to( e1.access_fee() );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
  }

  // check transfer_to( cross_class, cross_asset ) - positive delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_to( e2.access_fee(), ASSET( "0.200 TBD" ) );
        e1.access_fee().transfer_to( e2.access_hbd_balance(), HBD_asset( 200 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000 - 200, 500 - 200 );
    check_values( *escrow2, 1000, 1000 + 200, 500 + 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_to( any, ASSET( "0.200 TBD" ) );
      e1.access_fee().transfer_to( hbd, HBD_asset( 200 ) );
    } );
    check_values( *escrow1, 1000, 1000 - 200, 500 - 200 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_to( e2.access_fee(), ASSET( "0.200 TBD" ) );
      any.transfer_to( e2.access_hbd_balance(), HBD_asset( 200 ) );
    } );
    check_values( *escrow2, 1000, 1000 + 200, 500 + 200 );
  }

  // check transfer_to( cross_class, cross_asset ) - zero delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_to( e2.access_fee(), ASSET( "0.000 TBD" ) );
        e1.access_fee().transfer_to( e2.access_hbd_balance(), HBD_asset( 0 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    check_values( *escrow2, 1000, 1000, 500 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_to( any, ASSET( "0.000 TBD" ) );
      e1.access_fee().transfer_to( hbd, HBD_asset( 0 ) );
    } );
    check_values( *escrow1, 1000, 1000, 500 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_to( e2.access_fee(), ASSET( "0.000 TBD" ) );
      any.transfer_to( e2.access_hbd_balance(), HBD_asset( 0 ) );
    } );
    check_values( *escrow2, 1000, 1000, 500 );
  }

  // check transfer_to( cross_class, cross_asset ) - negative delta
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_to( e2.access_fee(), -ASSET( "0.200 TBD" ) );
        e1.access_fee().transfer_to( e2.access_hbd_balance(), -HBD_asset( 200 ) );
      } );
    } );
    check_values( *escrow1, 1000, 1000 + 200, 500 + 200 );
    check_values( *escrow2, 1000, 1000 - 200, 500 - 200 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      hbd.transfer_to( e1.access_fee(), -ASSET( "0.200 TBD" ) );
      any.transfer_to( e1.access_hbd_balance(), -HBD_asset( 200 ) );
    } );
    check_values( *escrow1, 1000, 1000 - 200, 500 - 200 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      e2.access_hbd_balance().transfer_to( any, -ASSET( "0.200 TBD" ) );
      e2.access_fee().transfer_to( hbd, -HBD_asset( 200 ) );
    } );
    check_values( *escrow2, 1000, 1000 + 200, 500 + 200 );
  }

  // check transfer_to( cross_class, cross_asset ) - balance underflow, positive delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hbd_balance().transfer_to( e2.access_fee(), ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_to( e2.access_hbd_balance(), HBD_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer asset to tiny_balance\"" );
  }

  // check transfer_to( cross_class, cross_asset ) - balance underflow, negative delta
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hbd_balance().transfer_to( e2.access_fee(), -ASSET( "1.200 TBD" ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer tiny_asset to balance\"" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_to( e2.access_hbd_balance(), -HBD_asset( 1200 ) );
        } );
      } );
    }, "this->is_valid() && source.is_valid() && \"transfer asset to tiny_balance\"" );
  }

  // check transfer_to( cross_class, cross_asset ) - asset mismatch
  {
    auto undo = db->start_undo_session();
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_hive_balance().transfer_to( e2.access_fee(), ASSET( "0.200 TBD" ) );
        } );
      } );
    }, "val.symbol.asset_num == _SYMBOL" );
    HIVE_REQUIRE_ASSERT(
    {
      db->modify( *escrow1, [&]( escrow_object& e1 )
      {
        db->modify( *escrow2, [&]( escrow_object& e2 )
        {
          e1.access_fee().transfer_to( e2.access_hive_balance(), HIVE_asset( 200 ) );
        } );
      } );
    }, "symbol == o.symbol && \"operator-=\"" );
  }

  // check transfer_to( cross_class, cross_asset ) with destination used as cross_asset
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_to( e2.access_fee(), e2.get_fee() );
        temp_HBD_balance temp;
        e2.access_hbd_balance().transfer_to( temp, HBD_asset( 600 ) ); // take away some balance, because otherwise next line would cause underflow
        e1.access_fee().transfer_to( e2.access_hbd_balance(), e2.get_hbd_balance() );
        e2.access_hbd_balance().transfer_from( temp );
      } );
    } );
    check_values( *escrow1, 1000, 1000 - 500, 500 - 400 );
    check_values( *escrow2, 1000, 1000 - 600 + 400 + 600, 500 + 500 );
  }

  // check transfer_to( cross_class )
  {
    auto undo = db->start_undo_session();
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      db->modify( *escrow2, [&]( escrow_object& e2 )
      {
        e1.access_hbd_balance().transfer_to( e2.access_fee() );
        e1.access_fee().transfer_to( e2.access_hbd_balance() );
      } );
    } );
    check_values( *escrow1, 1000, 1000 - 1000, 500 - 500 );
    check_values( *escrow2, 1000, 1000 + 500, 500 + 1000 );
  }
  // with temporaries
  {
    auto undo = db->start_undo_session();
    temp_HBD_balance hbd;
    temp_balance any( HBD_SYMBOL );
    db->modify( *escrow1, [&]( escrow_object& e1 )
    {
      e1.access_hbd_balance().transfer_to( any );
      e1.access_fee().transfer_to( hbd );
    } );
    check_values( *escrow1, 1000, 1000 - 1000, 500 - 500 );
    db->modify( *escrow2, [&]( escrow_object& e2 )
    {
      hbd.transfer_to( e2.access_fee() );
      any.transfer_to( e2.access_hbd_balance() );
    } );
    check_values( *escrow2, 1000, 1000 + 1000, 500 + 500 );
  }
}

BOOST_AUTO_TEST_CASE( removal_of_nonempty_balance_is_a_bug )
{
  BOOST_TEST_MESSAGE( "Testing: removal of chain object contaning nonempty balance is a bug" );

  ACTORS( DEFAULT_VESTING, (alice)(bob)(carol) );
  fund( "alice", HIVE_asset( 10000 ) );
  fund( "alice", HBD_asset( 10000 ) );
  generate_block();

  escrow_transfer( "alice", "bob", "carol", HIVE_asset( 1000 ), HBD_asset( 1000 ), ASSET( "0.500 TBD" ),
    "", fc::minutes( 10 ), fc::days( 7 ), 1, alice_private_key );
  generate_block();

  const auto* escrow = db->find_escrow( "alice", 1 );
  BOOST_REQUIRE_NE( escrow, nullptr );

  // you can't remove chain object that contains nonempty balance, because that would lead to destruction of funds
  HIVE_REQUIRE_ASSERT(
  {
    db->remove( *escrow );
  }, "hive_balance.is_empty() && hbd_balance.is_empty() && pending_fee.is_empty()" );

  // first the balances need to be freed - transfered to other external balances or officially burned
  temp_HIVE_balance hive;
  temp_HBD_balance hbd;
  temp_balance any( escrow->get_fee().symbol );
  db->modify( *escrow, [&]( escrow_object& e )
  {
    hive.transfer_from( e.access_hive_balance() );
    e.access_hbd_balance().transfer_to( hbd );
    any.transfer_from( e.access_fee() );
  } );
  db->remove( *escrow );
  db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
  {
    dgpo.burn_HIVE( hive );
    hbd.transfer_from( any );
    dgpo.burn_HBD( hbd, db->get_hbd_price() );
  } );
}

BOOST_AUTO_TEST_CASE( asset_conversion_test )
{
  BOOST_TEST_MESSAGE( "Testing asset conversions" );

  // dgpo supports converting some assets (only HIVE to HBD at the moment)
  // Use price that causes truncation: HBD_price(3, 7) means 3 HBD per 7 HIVE
  // HBD->HIVE conversion (for virtual_supply): (hbd_amount * 7) / 3 truncates
  // HIVE->HBD conversion: (hive_amount * 3) / 7 truncates

  set_price_feed( HBD_price( 3, 7 ) );
  generate_block();
  const auto& exchange_rate = db->get_hbd_price();

  // Accumulate truncation errors through multiple issue_HBD calls, then convert HIVE to HBD.
  // With update_virtual_supply=true the recalculation repairs accumulated truncation;
  // with false virtual_supply is not touched at all.
  auto test_convert = [&]( bool update_virtual_supply )
  {
    temp_HBD_balance hbd1, hbd2, hbd3;
    temp_HIVE_balance hive_to_convert;
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      // Issue 1 HBD three times: each adds (1*7)/3 = 2 HIVE to virtual_supply (truncated from 2.333)
      // Total added to virtual_supply: 3 * 2 = 6 HIVE (instead of correct 7)
      hbd1 = dgpo.issue_HBD( HBD_asset( 1 ), exchange_rate );
      hbd2 = dgpo.issue_HBD( HBD_asset( 1 ), exchange_rate );
      hbd3 = dgpo.issue_HBD( HBD_asset( 1 ), exchange_rate );
      hive_to_convert = dgpo.issue_HIVE( HIVE_asset( 7 ) );
    } );

    HIVE_asset virtual_before = db->get_dynamic_global_properties().get_virtual_supply();

    temp_HBD_balance converted;
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      converted = dgpo.convert_HIVE_to_HBD( hive_to_convert, exchange_rate, update_virtual_supply );
    } );

    HIVE_asset virtual_after = db->get_dynamic_global_properties().get_virtual_supply();
    // HIVE->HBD: (7 * 3) / 7 = 3 HBD
    BOOST_REQUIRE_EQUAL( converted, HBD_asset( 3 ) );

    if( update_virtual_supply )
    {
      // virtual_supply = current_hbd_supply * exchange_rate + current_supply
      // Single multiplication of total 6 HBD: (6*7)/3 = 14 HIVE - repairs accumulated truncation
      // The +1 difference vs virtual_before is the repaired truncation error (3 * floor(7/3) = 6 vs 7)
      BOOST_REQUIRE_EQUAL( virtual_after - virtual_before, HIVE_asset( 1 ) );
    }
    else
    {
      // virtual_supply is NOT recalculated - stays unchanged, truncation errors remain
      BOOST_REQUIRE_EQUAL( virtual_after, virtual_before );
    }

    // Clean up - merge all HBD into one balance to avoid further truncation in burns
    hbd1.transfer_to( converted );
    hbd2.transfer_to( converted );
    hbd3.transfer_to( converted );
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgpo )
    {
      dgpo.burn_HBD( converted, exchange_rate );
    } );
  };

  test_convert( true );
  test_convert( false );

}

BOOST_AUTO_TEST_CASE( genesis_keyauths )
{
  try
  {
    using hive::app::key_t;
    using hive::app::collected_keyauth_t;

    const auto rows = hive::app::operation_get_genesis_keyauths();
    auto rows_of = [&]( const std::string& account_name )
    {
      std::vector< collected_keyauth_t > result;
      std::copy_if( rows.begin(), rows.end(), std::back_inserter( result ),
        [&]( const collected_keyauth_t& row ) { return row.account_name == account_name; } );
      return result;
    };
    const std::vector< key_t > all_roles = { key_t::OWNER, key_t::ACTIVE, key_t::POSTING, key_t::MEMO };
    const fc::ecc::public_key_data no_key = public_key_type();

    for( const std::string account_name : { HIVE_MINER_ACCOUNT, HIVE_NULL_ACCOUNT } )
    {
      BOOST_TEST_MESSAGE( "checking " << account_name );
      const auto& genesis_auth = db->get< account_authority_object, by_account >( account_name );
      const auto account_rows = rows_of( account_name );
      BOOST_REQUIRE_EQUAL( account_rows.size(), all_roles.size() );
      for( size_t i = 0; i < 3; ++i )
      {
        const auto& row = account_rows[i];
        const shared_authority& auth = ( i == 0 ) ? genesis_auth.get_owner() : ( i == 1 ) ? genesis_auth.get_active() : genesis_auth.get_posting();
        BOOST_REQUIRE( row.key_kind == all_roles[i] );
        BOOST_REQUIRE_EQUAL( row.weight_threshold, auth.weight_threshold );
        BOOST_REQUIRE_EQUAL( row.weight_threshold, 1u );
        BOOST_REQUIRE( auth.key_auths.empty() && auth.account_auths.empty() );
        BOOST_REQUIRE( row.keyauth_variant );
        BOOST_REQUIRE( row.key_auth == no_key );
        BOOST_REQUIRE( row.account_auth.empty() );
        BOOST_REQUIRE_EQUAL( row.w, 0 );
        BOOST_REQUIRE( !row.key_exists );
      }
      const auto& memo = account_rows[3];
      BOOST_REQUIRE( memo.key_kind == key_t::MEMO );
      BOOST_REQUIRE_EQUAL( memo.weight_threshold, 0u );
      BOOST_REQUIRE( memo.key_auth == no_key );
      BOOST_REQUIRE_EQUAL( memo.w, 0 );
      BOOST_REQUIRE( memo.key_exists );
    }

    auto check_keyed = [&]( const std::string& account_name, const fc::ecc::public_key_data& key )
    {
      const auto account_rows = rows_of( account_name );
      BOOST_REQUIRE_EQUAL( account_rows.size(), all_roles.size() );
      for( size_t i = 0; i < account_rows.size(); ++i )
      {
        const auto& row = account_rows[i];
        BOOST_REQUIRE( row.key_kind == all_roles[i] );
        BOOST_REQUIRE_EQUAL( row.weight_threshold, 1u );
        BOOST_REQUIRE( row.keyauth_variant );
        BOOST_REQUIRE( row.key_auth == key );
        BOOST_REQUIRE( row.account_auth.empty() );
        BOOST_REQUIRE_EQUAL( row.w, 1 );
        BOOST_REQUIRE( row.key_exists );
      }
    };
    check_keyed( "steem", public_key_type( HIVE_STEEM_PUBLIC_KEY_STR ) );
    check_keyed( "initminer", public_key_type( HIVE_INIT_PUBLIC_KEY_STR ) );

    const auto temp_rows = rows_of( HIVE_TEMP_ACCOUNT );
    BOOST_REQUIRE_EQUAL( temp_rows.size(), all_roles.size() );
    for( size_t i = 0; i < temp_rows.size(); ++i )
    {
      const auto& row = temp_rows[i];
      BOOST_REQUIRE( row.key_kind == all_roles[i] );
      BOOST_REQUIRE_EQUAL( row.weight_threshold, 0u );
      BOOST_REQUIRE( row.key_auth == no_key );
      BOOST_REQUIRE_EQUAL( row.w, 0 );
      BOOST_REQUIRE_EQUAL( row.key_exists, row.key_kind == key_t::MEMO );
    }

    BOOST_REQUIRE_EQUAL( rows.size(), 5 * all_roles.size() );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( apply_notification_handlers_run_in_group_order, clean_database_fixture )
{
  try
  {
    std::vector< std::string > calls;
    auto record = [&]( const std::string& name ) { return [&calls, name]( const auto& ) { calls.push_back( name ); }; };
    auto record_op = [&]( const std::string& name )
    {
      return [&calls, name]( const operation_notification& note )
      {
        if( note.op.which() == operation::tag< transfer_to_vesting_operation >::value )
          calls.push_back( name );
      };
    };

    std::vector< database::signal_connection_ptr > connections;
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_transaction_handler( record( "pre_tx 1" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_operation_handler( record_op( "post_op 0" ), *db_plugin, 0 ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx -1" ), *db_plugin ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op -1" ), *db_plugin ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 1b" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_transaction_handler( record( "pre_tx -5" ), *db_plugin, -5 ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 0" ), *db_plugin, 0 ) );
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx 1b" ), *db_plugin, 1 ) );
    BOOST_SCOPE_EXIT( &connections ) { for( auto& c : connections ) hive::utilities::disconnect_signal( c ); } BOOST_SCOPE_EXIT_END

    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1000 ) );

    const std::vector< std::string > expected = { "pre_tx -5", "pre_tx 1",
      "pre_op -1", "pre_op 0", "pre_op 1a", "pre_op 1b", "post_op 0",
      "post_tx -1", "post_tx 1a", "post_tx 1b" };
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), expected.begin(), expected.end() );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( apply_notification_handler_exception_stops_emit, clean_database_fixture )
{
  try
  {
    std::vector< std::string > calls;
    bool fail_hard = true;
    auto first = db->add_pre_apply_operation_handler( [&]( const operation_notification& note )
    {
      if( note.op.which() != operation::tag< transfer_to_vesting_operation >::value )
        return;
      calls.push_back( "first" );
      if( fail_hard )
        HIVE_ASSERT( false, plugin_exception, "plugin failure" );
      FC_ASSERT( false, "ordinary failure" );
    }, *db_plugin, 0 );
    auto second = db->add_pre_apply_operation_handler( [&]( const operation_notification& note )
    {
      if( note.op.which() == operation::tag< transfer_to_vesting_operation >::value )
        calls.push_back( "second" );
    }, *db_plugin, 1 );
    BOOST_SCOPE_EXIT( &first, &second )
    {
      hive::utilities::disconnect_signal( first );
      hive::utilities::disconnect_signal( second );
    } BOOST_SCOPE_EXIT_END

    // a plugin_exception leaves the emit and fails the transaction
    const auto vests_before = db->get_account( HIVE_INIT_MINER_NAME ).get_vesting();
    HIVE_REQUIRE_THROW( vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1000 ) ), plugin_exception );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "first" } ) );
    BOOST_REQUIRE( db->get_account( HIVE_INIT_MINER_NAME ).get_vesting() == vests_before );

    // any other exception also skips the remaining handlers, but is only logged
    calls.clear();
    fail_hard = false;
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1000 ) );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "first" } ) );
    BOOST_REQUIRE( db->get_account( HIVE_INIT_MINER_NAME ).get_vesting() > vests_before );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( apply_notification_handlers_connect_and_disconnect, clean_database_fixture )
{
  try
  {
    std::vector< std::string > calls;
    database::signal_connection_ptr late, self, removed, kept;
    boost::signals2::connection late_handle;
    BOOST_SCOPE_EXIT( &late, &late_handle, &self, &removed, &kept )
    {
      late_handle.disconnect();
      hive::utilities::disconnect_signal( late );
      hive::utilities::disconnect_signal( self );
      hive::utilities::disconnect_signal( removed );
      hive::utilities::disconnect_signal( kept );
    } BOOST_SCOPE_EXIT_END

    // a handler connected during an emit is called from the next emit on
    self = db->add_pre_apply_transaction_handler( [&]( const transaction_notification& )
    {
      calls.push_back( "self" );
      if( !late )
        late = db->add_pre_apply_transaction_handler( [&]( const transaction_notification& ) { calls.push_back( "late" ); }, *db_plugin, 2 );
      else
        self->disconnect(); // disconnecting itself during an emit; the rest of the emit goes on
    }, *db_plugin, 0 );
    removed = db->add_pre_apply_transaction_handler( [&]( const transaction_notification& ) { calls.push_back( "removed" ); }, *db_plugin, 1 );
    kept = db->add_pre_apply_transaction_handler( [&]( const transaction_notification& ) { calls.push_back( "kept" ); }, *db_plugin, 1 );

    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1 ) );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "self", "removed", "kept" } ) );

    calls.clear();
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 2 ) );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "self", "removed", "kept", "late" } ) );
    BOOST_REQUIRE( !self->connected() );

    calls.clear();
    hive::utilities::disconnect_signal( removed );
    BOOST_REQUIRE( !removed );
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 3 ) );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "kept", "late" } ) );
    BOOST_REQUIRE( kept->connected() );

    // a connection dropped without disconnecting leaves the handler connected, as it did with signals2
    calls.clear();
    late_handle = *late;
    late.reset();
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 4 ) );
    BOOST_REQUIRE( ( calls == std::vector< std::string >{ "kept", "late" } ) );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( apply_notification_handlers_blocked_connection, clean_database_fixture )
{
  try
  {
    std::vector< std::string > calls;
    auto record = [&]( const std::string& name ) { return [&calls, name]( const auto& ) { calls.push_back( name ); }; };
    auto record_op = [&]( const std::string& name )
    {
      return [&calls, name]( const operation_notification& note )
      {
        if( note.op.which() == operation::tag< transfer_to_vesting_operation >::value )
          calls.push_back( name );
      };
    };

    // in each notification "1a" is the handler that gets blocked; "0" and "1b" sit before and after it
    std::vector< database::signal_connection_ptr > connections;
    connections.emplace_back( db->add_pre_apply_transaction_handler( record( "pre_tx 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_operation_handler( record_op( "post_op 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx 1a" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_transaction_handler( record( "pre_tx 1b" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 1b" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_operation_handler( record_op( "post_op 1b" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx 1b" ), *db_plugin, 1 ) );
    connections.emplace_back( db->add_pre_apply_transaction_handler( record( "pre_tx 0" ), *db_plugin, 0 ) );
    connections.emplace_back( db->add_pre_apply_operation_handler( record_op( "pre_op 0" ), *db_plugin, 0 ) );
    connections.emplace_back( db->add_post_apply_operation_handler( record_op( "post_op 0" ), *db_plugin, 0 ) );
    connections.emplace_back( db->add_post_apply_transaction_handler( record( "post_tx 0" ), *db_plugin, 0 ) );
    BOOST_SCOPE_EXIT( &connections ) { for( auto& c : connections ) hive::utilities::disconnect_signal( c ); } BOOST_SCOPE_EXIT_END

    const std::vector< std::string > all = { "pre_tx 0", "pre_tx 1a", "pre_tx 1b",
      "pre_op 0", "pre_op 1a", "pre_op 1b", "post_op 0", "post_op 1a", "post_op 1b",
      "post_tx 0", "post_tx 1a", "post_tx 1b" };
    auto all_but = [&]( const std::vector< std::string >& skipped )
    {
      std::vector< std::string > result;
      std::copy_if( all.begin(), all.end(), std::back_inserter( result ),
        [&]( const std::string& name ) { return std::find( skipped.begin(), skipped.end(), name ) == skipped.end(); } );
      return result;
    };

    std::vector< boost::signals2::shared_connection_block > blocks;
    for( size_t i = 0; i < 4; ++i )
      blocks.emplace_back( *connections[i] );
    for( size_t i = 0; i < 4; ++i )
    {
      BOOST_REQUIRE( connections[i]->blocked() );
      BOOST_REQUIRE( !connections[i+4]->blocked() );
    }

    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1 ) );
    auto expected = all_but( { "pre_tx 1a", "pre_op 1a", "post_op 1a", "post_tx 1a" } );
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), expected.begin(), expected.end() );

    calls.clear();
    for( auto& block : blocks )
      block.unblock();
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 2 ) );
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), all.begin(), all.end() );

    // blocked again (as sql_serializer does between blocks), then released by the block's destruction
    calls.clear();
    blocks[1].block();
    {
      boost::signals2::shared_connection_block scoped( *connections[2] );
      vest( HIVE_INIT_MINER_NAME, HIVE_asset( 3 ) );
    }
    expected = all_but( { "pre_op 1a", "post_op 1a" } );
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), expected.begin(), expected.end() );

    calls.clear();
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 4 ) );
    expected = all_but( { "pre_op 1a" } );
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), expected.begin(), expected.end() );

    calls.clear();
    blocks.clear();
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 5 ) );
    BOOST_REQUIRE_EQUAL_COLLECTIONS( calls.begin(), calls.end(), all.begin(), all.end() );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE( advanced_benchmark_tests )

using hive::chain::util::advanced_benchmark_dumper;

BOOST_AUTO_TEST_CASE( nested_measurements )
{
  try
  {
    const auto sleep_time = std::chrono::milliseconds( 50 );
    const uint64_t sleep_ns = std::chrono::duration_cast< std::chrono::nanoseconds >( sleep_time ).count();

    const auto outer_counter = advanced_benchmark_dumper::register_counter( "test", "outer" );
    const auto middle_counter = advanced_benchmark_dumper::register_counter( "test", "middle" );
    const auto inner_counter = advanced_benchmark_dumper::register_counter( "test", "inner" );
    BOOST_REQUIRE_EQUAL( advanced_benchmark_dumper::register_counter( "test", "outer" ), outer_counter );
    BOOST_REQUIRE_NE( advanced_benchmark_dumper::register_counter( "other", "outer" ), outer_counter );

    advanced_benchmark_dumper dumper;
    {
      advanced_benchmark_dumper::measurement not_enabled( dumper );
      not_enabled.stop( outer_counter );
    }
    BOOST_REQUIRE( dumper.get_summary( 0 ).items.empty() );

    dumper.set_enabled( true );
    {
      advanced_benchmark_dumper::measurement outer( dumper );
      std::this_thread::sleep_for( sleep_time );
      {
        advanced_benchmark_dumper::measurement middle( dumper );
        {
          advanced_benchmark_dumper::measurement inner( dumper );
          std::this_thread::sleep_for( sleep_time );
          inner.stop( inner_counter );
        }
        std::this_thread::sleep_for( sleep_time );
        middle.stop( middle_counter, 2 );
      }
      {
        // measurement that ends without stop (e.g. there turned out to be nothing to count) is not counted anywhere
        advanced_benchmark_dumper::measurement discarded( dumper );
        std::this_thread::sleep_for( sleep_time );
      }
      // the same for measurement interrupted by exception
      auto interrupted = [&]()
      {
        advanced_benchmark_dumper::measurement discarded( dumper );
        std::this_thread::sleep_for( sleep_time );
        throw std::runtime_error( "interrupted measurement" );
      };
      BOOST_REQUIRE_THROW( interrupted(), std::runtime_error );
      outer.stop( outer_counter );
    }

    const auto summary = dumper.get_summary( 5 );
    BOOST_REQUIRE_EQUAL( summary.block_number, 5u );
    BOOST_REQUIRE_EQUAL( summary.items.size(), 3u );
    const std::vector< std::string > names = { "inner", "middle", "outer" }; // sorted by name
    const std::vector< uint64_t > counts = { 1, 2, 1 };
    uint64_t total_time = 0;
    for( size_t i = 0; i < summary.items.size(); ++i )
    {
      const auto& item = summary.items[i];
      BOOST_TEST_MESSAGE( item.op_name << ": " << item.time << " ns" );
      BOOST_REQUIRE_EQUAL( item.context, "test" );
      BOOST_REQUIRE_EQUAL( item.op_name, names[i] );
      BOOST_REQUIRE_EQUAL( item.count, counts[i] );
      BOOST_REQUIRE_EQUAL( item.time_per_count, ( item.time + item.count - 1 ) / item.count );
      // every measurement slept once by itself, time of nested and discarded measurements is not included
      BOOST_REQUIRE_GE( item.time, sleep_ns );
      BOOST_REQUIRE_LT( item.time, 2 * sleep_ns );
      total_time += item.time;
    }
    BOOST_REQUIRE_EQUAL( summary.total_time, total_time );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( dump_to_file )
{
  try
  {
    fc::temp_directory dir( hive::utilities::temp_directory_path() );
    const fc::path file = dir.path() / "advanced_benchmark.json";

    advanced_benchmark_dumper dumper;
    dumper.set_enabled( true );
    auto measure = [&]( const std::string& context, const std::string& name, uint64_t count )
    {
      advanced_benchmark_dumper::measurement benchmark( dumper );
      benchmark.stop( advanced_benchmark_dumper::register_counter( context, name ), count );
    };
    measure( "test", "b", 3 );
    dumper.dump( 1 ); // no file set - nothing to do
    BOOST_REQUIRE( !fc::exists( file ) );

    dumper.set_file_name( file.string() );
    dumper.dump( 2 );
    measure( "test", "a", 1 );
    measure( "other", "b", 2 );
    measure( "test", "b", 1 );
    dumper.dump( 3 ); // overwrites previous content

    const auto expected = dumper.get_summary( 3 );
    const auto dumped = fc::json::from_file( file, fc::json::format_validation_mode::full ).as< advanced_benchmark_dumper::summary >();
    BOOST_REQUIRE( !fc::exists( file.string() + ".tmp" ) );
    BOOST_REQUIRE_EQUAL( dumped.block_number, 3u );
    BOOST_REQUIRE_EQUAL( dumped.total_time, expected.total_time );
    BOOST_REQUIRE_EQUAL( dumped.items.size(), 3u );
    // sorted by name, then by context
    const std::vector< std::pair< std::string, std::string > > order = { { "test", "a" }, { "other", "b" }, { "test", "b" } };
    const std::vector< uint64_t > counts = { 1, 2, 4 };
    for( size_t i = 0; i < dumped.items.size(); ++i )
    {
      BOOST_REQUIRE_EQUAL( dumped.items[i].context, order[i].first );
      BOOST_REQUIRE_EQUAL( dumped.items[i].op_name, order[i].second );
      BOOST_REQUIRE_EQUAL( dumped.items[i].count, counts[i] );
      BOOST_REQUIRE_EQUAL( dumped.items[i].time, expected.items[i].time );
      BOOST_REQUIRE_EQUAL( dumped.items[i].time_per_count, expected.items[i].time_per_count );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( reaction_to_virtual_operation, clean_database_fixture )
{
  try
  {
    // plugin reaction to notification on virtual operation emitted by evaluator is measured inside measurement
    // of that evaluator, but it has to be counted only in its own counter
    const auto sleep_time = std::chrono::milliseconds( 50 );
    const uint64_t sleep_ns = std::chrono::duration_cast< std::chrono::nanoseconds >( sleep_time ).count();

    auto connection = db->add_pre_apply_operation_handler( [sleep_time]( const operation_notification& note )
    {
      if( note.op.which() == operation::tag< transfer_to_vesting_completed_operation >::value )
        std::this_thread::sleep_for( sleep_time );
    }, *db_plugin );
    BOOST_SCOPE_EXIT( &connection ) { hive::utilities::disconnect_signal( connection ); } BOOST_SCOPE_EXIT_END

    auto& dumper = db->get_benchmark_dumper();
    dumper.set_enabled( true );
    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 1000 ) );
    dumper.set_enabled( false );

    const auto summary = dumper.get_summary( db->head_block_num() );
    auto find_item = [&]( const std::string& context, const std::string& name )
    {
      auto it = std::find_if( summary.items.begin(), summary.items.end(), [&]( const advanced_benchmark_dumper::item& i )
      {
        return i.context == context && i.op_name == name;
      } );
      BOOST_REQUIRE_MESSAGE( it != summary.items.end(), "missing measurement of " << name << " in context '" << context << "'" );
      return *it;
    };
    const auto evaluator = find_item( "", "hive::protocol::transfer_to_vesting_operation" );
    const auto reaction = find_item( "pre->" HIVE_DEBUG_NODE_PLUGIN_NAME, "hive::protocol::transfer_to_vesting_completed_operation" );
    BOOST_TEST_MESSAGE( "evaluator: " << evaluator.time << " ns, reaction: " << reaction.time << " ns" );
    BOOST_REQUIRE_EQUAL( evaluator.count, 1u );
    BOOST_REQUIRE_EQUAL( reaction.count, 1u );
    BOOST_REQUIRE_GE( reaction.time, sleep_ns );
    BOOST_REQUIRE_LT( evaluator.time, sleep_ns );
  }
  FC_LOG_AND_RETHROW()
}


BOOST_AUTO_TEST_SUITE_END()


BOOST_AUTO_TEST_SUITE( witness_version_tally_tests )

namespace
{
  using hive::chain::witness_version_report;
  using hive::chain::tally_witness_versions;
  using hive::protocol::version;
  using hive::protocol::hardfork_version;

  const uint32_t hf28_time = 1763557200; // 2025-11-19T13:00:00, the vote for HF28 on mainnet
  const uint32_t hf29_time = 1800000000;
  const uint32_t far_future = 4102444800;

  witness_version_report make_report( const version& running, const hardfork_version& vote, uint32_t vote_time )
  {
    witness_version_report report;
    report.running_version = running;
    report.hardfork_version_vote = vote;
    report.hardfork_time_vote = fc::time_point_sec( vote_time );
    return report;
  }
}

/// What the mainnet schedule reported when the canonical tally was introduced: 20 witnesses on 1.28.8, one on 1.28.7,
/// all 21 voting for HF28. The result equals the stored one (majority 1.28.8, next hardfork 1.28 at its time).
BOOST_AUTO_TEST_CASE( schedule_of_today_gives_the_stored_result )
{
  std::vector< witness_version_report > reports( 20, make_report( version( 1, 28, 8 ), hardfork_version( 1, 28 ), hf28_time ) );
  reports.push_back( make_report( version( 1, 28, 7 ), hardfork_version( 1, 28 ), hf28_time ) );
  const auto tally = tally_witness_versions( reports, 17 );
  BOOST_REQUIRE( tally.majority_version.valid() );
  BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, version( 1, 28, 8 ).v_num );
  BOOST_REQUIRE( tally.hardfork_vote.valid() );
  BOOST_REQUIRE_EQUAL( tally.hardfork_vote->first.v_num, hardfork_version( 1, 28 ).v_num );
  BOOST_REQUIRE_EQUAL( tally.hardfork_vote->second.sec_since_epoch(), hf28_time );
}

/// A vote spelled 0.29 counts as 1.29 wherever it stands in the schedule, so five such votes next to sixteen 1.29 votes
/// give one vote of 21 in the 1.29 spelling (the original tally could keep the first voter's 0.29 spelling, which
/// process_hardforks never activates).
BOOST_AUTO_TEST_CASE( vote_in_the_legacy_spelling_counts_as_the_current_one )
{
  for( size_t first_rogue = 0; first_rogue <= 16; ++first_rogue )
  {
    std::vector< witness_version_report > reports( 21, make_report( version( 1, 28, 9 ), hardfork_version( 1, 29 ), hf29_time ) );
    for( size_t i = first_rogue; i < first_rogue + 5; ++i )
      reports[ i ].hardfork_version_vote = hardfork_version( 0, 29 );
    const auto tally = tally_witness_versions( reports, 17 );
    BOOST_REQUIRE( tally.hardfork_vote.valid() );
    BOOST_REQUIRE_EQUAL( tally.hardfork_vote->first.v_num, hardfork_version( 1, 29 ).v_num );
    BOOST_REQUIRE_EQUAL( tally.hardfork_vote->second.sec_since_epoch(), hf29_time );
  }
}

/// The inputs of the container-level probe of the audit: (0.30, HF29 time), (0.29, far future) and 19 x (1.29, HF29
/// time). The original tally gave different buckets depending on the order and on the Boost release; this one gives
/// the 1.29 vote of 19 for every placement of the two odd votes (all 420 ordered pairs of positions).
BOOST_AUTO_TEST_CASE( mixed_majors_give_one_result_in_every_order )
{
  for( size_t a = 0; a < 21; ++a )
    for( size_t b = 0; b < 21; ++b )
    {
      if( a == b )
        continue;
      std::vector< witness_version_report > reports( 21, make_report( version( 1, 28, 9 ), hardfork_version( 1, 29 ), hf29_time ) );
      reports[ a ].hardfork_version_vote = hardfork_version( 0, 30 );
      reports[ b ].hardfork_version_vote = hardfork_version( 0, 29 );
      reports[ b ].hardfork_time_vote = fc::time_point_sec( far_future );
      const auto tally = tally_witness_versions( reports, 17 );
      BOOST_REQUIRE( tally.hardfork_vote.valid() );
      BOOST_REQUIRE_EQUAL( tally.hardfork_vote->first.v_num, hardfork_version( 1, 29 ).v_num );
      BOOST_REQUIRE_EQUAL( tally.hardfork_vote->second.sec_since_epoch(), hf29_time );
      BOOST_REQUIRE( tally.majority_version.valid() );
      BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, version( 1, 28, 9 ).v_num );
    }
}

/// A running version spelled 0.x counts as 1.x, so a few witnesses that report a high version in any spelling do not
/// move the majority, which needs 17 witnesses on that version or a newer one.
BOOST_AUTO_TEST_CASE( few_high_running_versions_do_not_move_the_majority )
{
  for( size_t odd = 1; odd <= 4; ++odd )
    for( size_t first = 0; first + odd <= 21; ++first )
    {
      std::vector< witness_version_report > reports( 21, make_report( version( 1, 28, 9 ), hardfork_version( 1, 28 ), hf28_time ) );
      for( size_t i = first; i < first + odd; ++i )
        reports[ i ].running_version = ( i % 2 ) ? version( 0, 30, 0 ) : version( 1, 30, 0 );
      const auto tally = tally_witness_versions( reports, 17 );
      BOOST_REQUIRE( tally.majority_version.valid() );
      BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, version( 1, 28, 9 ).v_num );
    }

  // 17 witnesses on 1.28.9 or newer (any spelling) make 1.28.9 the majority, 16 do not
  std::vector< witness_version_report > reports( 21, make_report( version( 1, 28, 8 ), hardfork_version( 1, 28 ), hf28_time ) );
  for( size_t i = 0; i < 16; ++i )
    reports[ i ].running_version = ( i < 8 ) ? version( 1, 28, 9 ) : version( 0, 29, 0 );
  auto tally = tally_witness_versions( reports, 17 );
  BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, version( 1, 28, 8 ).v_num );
  reports[ 16 ].running_version = version( 1, 28, 9 );
  tally = tally_witness_versions( reports, 17 );
  BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, version( 1, 28, 9 ).v_num );
}

/// Witnesses that never voted keep the default vote (0.0 at time 0), which stays 0.0 and never forms a vote with the
/// others; without 17 equal votes there is no vote at all; witnesses that never reported a version count as 0.0.0.
BOOST_AUTO_TEST_CASE( default_votes_and_no_majority )
{
  std::vector< witness_version_report > reports( 21, make_report( version( 1, 28, 8 ), hardfork_version( 1, 28 ), hf28_time ) );
  for( size_t i = 0; i < 4; ++i )
    reports[ i ].hardfork_version_vote = hardfork_version( 0, 0 ), reports[ i ].hardfork_time_vote = fc::time_point_sec( 0 );
  auto tally = tally_witness_versions( reports, 17 );
  BOOST_REQUIRE( tally.hardfork_vote.valid() );
  BOOST_REQUIRE_EQUAL( tally.hardfork_vote->first.v_num, hardfork_version( 1, 28 ).v_num );

  reports[ 4 ].hardfork_version_vote = hardfork_version( 0, 0 ), reports[ 4 ].hardfork_time_vote = fc::time_point_sec( 0 );
  tally = tally_witness_versions( reports, 17 );
  BOOST_REQUIRE( !tally.hardfork_vote.valid() );

  tally = tally_witness_versions( std::vector< witness_version_report >( 3, reports[ 5 ] ), 17 );
  BOOST_REQUIRE( !tally.hardfork_vote.valid() );
  BOOST_REQUIRE( !tally.majority_version.valid() );

  // a fresh chain: nobody reported or voted yet; the tally keeps 0.0.0 and the default vote, as the original one did
  std::vector< witness_version_report > fresh( 21, make_report( version(), hardfork_version(), 0 ) );
  tally = tally_witness_versions( fresh, 17 );
  BOOST_REQUIRE( tally.majority_version.valid() );
  BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, 0u );
  BOOST_REQUIRE( tally.hardfork_vote.valid() );
  BOOST_REQUIRE_EQUAL( tally.hardfork_vote->first.v_num, 0u );
  BOOST_REQUIRE_EQUAL( tally.hardfork_vote->second.sec_since_epoch(), 0u );

  // ten witnesses on 1.29.0, eleven that never reported: the majority is 0.0.0, as in the original tally
  for( size_t i = 0; i < 10; ++i )
    fresh[ i ].running_version = version( 1, 29, 0 );
  tally = tally_witness_versions( fresh, 17 );
  BOOST_REQUIRE_EQUAL( tally.majority_version->v_num, 0u );
}

BOOST_AUTO_TEST_SUITE_END()
