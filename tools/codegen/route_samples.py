"""Synthetic C++ initializers for REST requests that reject an empty body or query.

Supply only enough data to reach the recording transport. Keep the expected query
next to its input so the tests check repeated keys, escaping and parameter order.
"""

ORDER = ('.ticker = "KXTEST", .side = BookSide::Bid, .count = "1.00", .price = "0.45", '
         '.time_in_force = TimeInForce::GoodTillCanceled, '
         '.self_trade_prevention_type = SelfTradePreventionType::TakerAtCross')

BODIES = {
    "SetEventContractExitTriggerRequest": '.stop_loss_price = "0.20"',
    "CreateOrderV2Request": ORDER,
    "BatchCreateOrdersV2Request": ".orders = {{" + ORDER + "}}",
    "BatchCancelOrdersV2Request": '.orders = {{.order_id = "o-1"}}',
    "CreateOrderWithExitTriggerRequest": ORDER + ', .exit_trigger = {.stop_loss_price = "0.20"}',
    "AmendOrderV2Request": '.ticker = "KXTEST", .side = BookSide::Bid, .count = "2.00"',
    "DecreaseOrderV2Request": '.reduce_by = "1.00"',
    "CreateOrderGroupRequest": ".contracts_limit = 10",
    "UpdateOrderGroupLimitRequest": ".contracts_limit = 20",
    "UpdateOrderGroupMultiplierRequest": '.market_ticker = "KXTEST", .multiplier = 0',
    "IntraExchangeInstanceTransferRequest": (
        ".source = ExchangeInstance::EventContract, .destination = ExchangeInstance::Margined, .amount = 10000"),
    "ApplySubaccountTransferRequest": '.client_transfer_id = "t-1", .to_subaccount = 1, .amount_cents = 100',
    "ProposeBlockTradeRequest": (
        '.buyer_user_id = "buyer", .seller_user_id = "seller", .market_ticker = "KXTEST", '
        '.price_centi_cents = 4500, .centicount = 100, .maker_side = Side::Yes, .expiration_ts = "2030-01-01T00:00:00Z"'),
    "CreateRFQRequest": '.market_ticker = "KXTEST", .contracts_fp = "1.00"',
    "AcceptQuoteRequest": ".accepted_side = Side::Yes",
    "CreateRFQBatchRequest": (
        '.children = {{.market_ticker = "KXA"}, {.market_ticker = "KXB"}}, .contracts_fp = "1.00"'),
    "AcceptRFQBatchRequest": (
        '.accepted_side = Side::Yes, .min_bids = {{.rfq_id = "a", .bid_dollars = "0.45"}, '
        '{.rfq_id = "b", .bid_dollars = "0.50"}}'),
    "CreateRFQBatchQuoteRequest": (
        '.quotes = {{.rfq_id = "a", .yes_bid = "0.45", .no_bid = "0.50"}, '
        '{.rfq_id = "b", .yes_bid = "0.30", .no_bid = "0.60"}}'),
    "CreateQuoteRequest": '.rfq_id = "a", .yes_bid = "0.45", .no_bid = "0.50"',
    "CreateApiKeyRequest": '.name = "test", .public_key = "test-key"',
    "GenerateApiKeyRequest": '.name = "test"',
    "CreateWeatherPointMarketRequest": (
        '.variable = WeatherPointVariable::MaxTemp, .strike_type = WeatherPointStrikeType::Greater, '
        '.floor_value = 70, .date = "2030-01-01", .end_hour = 24, .timezone = "UTC"'),
    "CreateConcertCancellationMarketRequest": (
        '.jambase_event_id = "jambase:123", .scheduled_date = "2030-01-01", .cover = ConcertCover::Cancelled'),
    "CreateFlightDisruptionMarketRequest": (
        '.carrier = "AA", .flight_number = "100", .departure_airport = "JFK", .arrival_airport = "LAX", '
        '.scheduled_date = "2030-01-01", .cover = FlightCover::Cancelled'),
    "CreateMarketInMultivariateEventCollectionRequest": (
        '.selected_markets = {{.market_ticker = "KXA", .event_ticker = "KX", .side = Side::Yes}}'),
    "CreateFCMSubtraderRequest": '.subtrader_suffix = "abc"',
    "UpdateFCMEventContractDailyCapRequest": '.subtrader_id = "s-1", .limit = "10.00"',
    "UpdateFCMSubtraderBlockedCategoriesRequest": '.subtrader_id = "s-1", .category = "Sports", .blocked = true',
    "CreateFCMPositionTransferRequest": (
        '.source_subtrader_id = "s-1", .target_subtrader_id = "s-2", .market_ticker = "KXTEST", '
        '.position_centicount = 100, .price_centicents = 4500'),
}

PERIOD = (".start_ts = 60, .end_ts = 120, .period_interval = 1", "start_ts=60&end_ts=120&period_interval=1")
SUBTRADER = ('.subtrader_id = "s-1"', "subtrader_id=s-1")

QUERIES = {
    "GetMarketCandlesticksParams": PERIOD,
    "GetMarketCandlesticksByEventParams": PERIOD,
    "GetMarketCandlesticksHistoricalParams": PERIOD,
    "GetMarketOrderbooksParams": ('.tickers = {"KXA", "KXB"}', "tickers=KXA&tickers=KXB"),
    "BatchGetMarketCandlesticksParams": ('.market_tickers = "KXA,KXB", ' + PERIOD[0],
                                        "market_tickers=KXA%2CKXB&" + PERIOD[1]),
    "GetEventForecastPercentilesHistoryParams": (".percentiles = {10, 90}, " + PERIOD[0],
                                                 "percentiles=10&percentiles=90&" + PERIOD[1]),
    "GetLiveDatasParams": ('.milestone_ids = {"m-1"}', "milestone_ids=m-1"),
    "GetMilestonesParams": (".limit = 10", "limit=10"),
    "GetConcertsParams": ('.metro_id = "nyc"', "metro_id=nyc"),
    "SearchConcertsParams": ('.q = "New York"', "q=New%20York"),
    "GetFlightsParams": ('.carrier = "AA", .flight_number = "100", .date = "2030-01-01"',
                         "carrier=AA&flight_number=100&date=2030-01-01"),
    "DeleteFcmEventContractDailyCapParams": SUBTRADER,
    "GetFcmSubtraderBlockedCategoriesParams": SUBTRADER,
}
