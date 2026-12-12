/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <unity.h>

#include "test.h"
#include "CentralLinkSubscribers.h"

// Handles as an app sees them on a SmartSpin2K: Indoor Bike Data (notify) and the control point (indicate).
static constexpr uint16_t kBikeData     = 42;
static constexpr uint16_t kControlPoint = 47;

// A client on a link the SmartSpin2K opened subscribes: its subscriptions are recorded and come back out the way each
// was asked for.
void TestCentralLinkSubscribers::test_records_and_reports_subscriptions(void) {
  CentralLinkSubscribers<4> subs;
  TEST_ASSERT_TRUE(subs.update(1, kBikeData, true, false));
  TEST_ASSERT_TRUE(subs.update(1, kControlPoint, false, true));

  uint16_t conns[4];
  bool indicate[4];
  TEST_ASSERT_EQUAL_UINT(1, subs.collect(kBikeData, conns, indicate, 4));
  TEST_ASSERT_EQUAL_UINT16(1, conns[0]);
  TEST_ASSERT_FALSE(indicate[0]);

  TEST_ASSERT_EQUAL_UINT(1, subs.collect(kControlPoint, conns, indicate, 4));
  TEST_ASSERT_TRUE_MESSAGE(indicate[0], "the control point answers by indication");

  TEST_ASSERT_EQUAL_UINT(0, subs.collect(99, conns, indicate, 4));
}

// Subscribing again changes the entry rather than adding a second one; switching off removes it.
void TestCentralLinkSubscribers::test_resubscribe_and_unsubscribe(void) {
  CentralLinkSubscribers<4> subs;
  subs.update(1, kBikeData, true, false);
  subs.update(1, kBikeData, true, false);
  TEST_ASSERT_EQUAL_UINT(1, subs.size());

  subs.update(1, kBikeData, false, true);
  uint16_t conns[4];
  bool indicate[4];
  TEST_ASSERT_EQUAL_UINT(1, subs.collect(kBikeData, conns, indicate, 4));
  TEST_ASSERT_TRUE(indicate[0]);

  subs.update(1, kBikeData, false, false);
  TEST_ASSERT_EQUAL_UINT(0, subs.size());
  TEST_ASSERT_TRUE_MESSAGE(subs.update(2, kBikeData, false, false), "switching off something never on is fine");
  TEST_ASSERT_EQUAL_UINT(0, subs.size());
}

// A lost link forgets only its own subscriptions.
void TestCentralLinkSubscribers::test_disconnect_forgets_only_that_link(void) {
  CentralLinkSubscribers<4> subs;
  subs.update(1, kBikeData, true, false);
  subs.update(1, kControlPoint, false, true);
  subs.update(2, kBikeData, true, false);
  TEST_ASSERT_TRUE(subs.contains(1, kControlPoint));
  subs.removeConnection(1);
  TEST_ASSERT_EQUAL_UINT(1, subs.size());
  TEST_ASSERT_FALSE_MESSAGE(subs.contains(1, kControlPoint), "a send already copied for a gone link is skipped");
  TEST_ASSERT_TRUE(subs.contains(2, kBikeData));

  uint16_t conns[4];
  bool indicate[4];
  TEST_ASSERT_EQUAL_UINT(1, subs.collect(kBikeData, conns, indicate, 4));
  TEST_ASSERT_EQUAL_UINT16(2, conns[0]);
  TEST_ASSERT_EQUAL_UINT(0, subs.collect(kControlPoint, conns, indicate, 4));
}

// Full: a new subscription is refused (and reported), existing ones keep working, and a freed slot is reused.
void TestCentralLinkSubscribers::test_full_table(void) {
  CentralLinkSubscribers<2> subs;
  TEST_ASSERT_TRUE(subs.update(1, kBikeData, true, false));
  TEST_ASSERT_TRUE(subs.update(1, kControlPoint, false, true));
  TEST_ASSERT_FALSE(subs.update(2, kBikeData, true, false));
  TEST_ASSERT_TRUE_MESSAGE(subs.update(1, kBikeData, false, true), "changing an existing entry still works when full");

  subs.removeConnection(1);
  TEST_ASSERT_TRUE(subs.update(2, kBikeData, true, false));

  uint16_t conns[1];
  bool indicate[1];
  subs.update(3, kBikeData, true, false);
  TEST_ASSERT_EQUAL_UINT_MESSAGE(1, subs.collect(kBikeData, conns, indicate, 1), "collect never writes past max");
}
