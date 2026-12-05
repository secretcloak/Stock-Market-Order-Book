# gen_random.awk -- generator for random_2000.in (kept for reference: awk
# random number generators differ between implementations, so the checked-in
# .in file, not this script, is the test input).
#   awk -v n=2000 -f gen_random.awk > random_2000.in
# Prices 95.00-104.99; ids for cancel/reduce are drawn from the ids the CLI
# has handed out so far (approximately: one per order command).
BEGIN {
    srand(7);
    if (n == 0) n = 2000;
    split("|| gtc| fak| ioc| fok| gfd", tifs, "|");
    orders = 0;
    for (i = 0; i < n; i++) {
        r = rand();
        if (r < 0.55) {
            side = (rand() < 0.5) ? "buy" : "sell";
            price = sprintf("%d.%02d", 95 + int(rand() * 10), int(rand() * 100));
            qty = 1 + int(rand() * 100);
            tif = tifs[1 + int(rand() * 7)];
            print side " " price " " qty tif;
            orders++;
        } else if (r < 0.63) {
            print "market " ((rand() < 0.5) ? "buy" : "sell") " " (1 + int(rand() * 150));
            orders++;
        } else if (r < 0.80) {
            print "cancel " (1 + int(rand() * (orders + 2)));
        } else if (r < 0.92) {
            print "reduce " (1 + int(rand() * (orders + 2))) " " (1 + int(rand() * 60));
        } else if (r < 0.94) {
            print "advanceday";
        } else if (r < 0.96) {
            print "book " (1 + int(rand() * 12));
        } else if (r < 0.98) {
            print "orders " (1 + int(rand() * 6));
        } else {
            print "trades " (1 + int(rand() * 8));
        }
    }
}
