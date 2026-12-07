# gen_random.awk -- generator for random_2000.in and random_v2_2000.in (kept
# for reference: awk random number generators differ between
# implementations, so the checked-in .in files, not this script, are the
# test inputs).
#   awk -v n=2000 -f gen_random.awk > random_2000.in
#   awk -v n=2000 -v v2=1 -f gen_random.awk > random_v2_2000.in
# Prices 95.00-104.99; ids for cancel/reduce are drawn from the ids the CLI
# has handed out so far (approximately: one per order command), ids for
# modify from the most recent ones.
# v2=1 adds post-only orders, 'modify' and 'last', makes most limit orders
# passive (and uses another seed).
BEGIN {
    srand(v2 ? 11 : 7);
    if (n == 0) n = 2000;
    split("|| gtc| fak| ioc| fok| gfd", tifs, "|");
    orders = 0;
    for (i = 0; i < n; i++) {
        if (v2) {
            r = rand();
            if (r < 0.12) {
                # Mostly recent ids, which are more likely to still rest.
                id = orders + 1 - int(rand() * 20);
                if (id < 1) id = 1;
                price = sprintf("%d.%02d", 95 + int(rand() * 10), int(rand() * 100));
                print "modify " id " " price " " (1 + int(rand() * 100));
                continue;
            } else if (r < 0.15) {
                print "last";
                continue;
            }
        }
        r = rand();
        if (r < 0.55) {
            side = (rand() < 0.5) ? "buy" : "sell";
            price = sprintf("%d.%02d", 95 + int(rand() * 10), int(rand() * 100));
            if (v2 && rand() < 0.7) {
                # Mostly passive (buys 95-99.99, sells 100-104.99), so orders
                # rest long enough to be modified.
                price = sprintf("%d.%02d", (side == "buy" ? 95 : 100) + int(rand() * 5), int(rand() * 100));
            }
            qty = 1 + int(rand() * 100);
            tif = tifs[1 + int(rand() * 7)];
            post = "";
            if (v2 && rand() < 0.25) post = " post";
            print side " " price " " qty tif post;
            # A post-only fak/ioc/fok order is rejected and uses no id.
            if (post == "" || tif == "" || tif == " gtc" || tif == " gfd") orders++;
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
