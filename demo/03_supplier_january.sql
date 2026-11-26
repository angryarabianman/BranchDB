-- A month later: the next price list, again on its own branch.
BRANCH supplier_jan;
CHECKOUT supplier_jan;
IMPORT 'supplier_january.csv' INTO catalog MODE REPLACE;
DIFF;
COMMIT 'supplier price list, January';

-- This time the shop changed some of the same rows.
CHECKOUT main;
UPDATE catalog SET price = 29 WHERE sku = 1001;
DELETE FROM catalog WHERE sku = 1005;
UPDATE catalog SET name = 'Washer 6mm A2' WHERE sku = 1003;
INSERT INTO catalog VALUES (1011, 'Hook 5mm', 20, TRUE);
COMMIT 'shop: promo price, range cleanup, new hook';

-- The merge stops: four rows were changed differently on both sides.
MERGE supplier_jan;
-- Nothing is committed yet; the non-conflicting part (price of 1008) is already applied.
STATUS;
SELECT sku, name, price FROM catalog WHERE sku = 1008;
-- Ordinary writes are refused while the merge is open.
-- Resolve each conflict in its own way:
RESOLVE catalog (1001) USING THEIRS;
RESOLVE catalog (1003) USING OURS;
RESOLVE catalog (1005) USING DELETE;
RESOLVE catalog (1011) USING VALUES (1011, 'Hook 5mm', 22, TRUE);
CONFLICTS;
MERGE COMMIT 'merge January price list, conflicts resolved by hand';

SELECT * FROM catalog;
LOG;
-- Any earlier state is still readable.
SELECT sku, name, price FROM catalog AS OF c1 WHERE sku <= 1003;
SELECT COUNT(*) FROM catalog AS OF supplier_dec;
DIFF c1 main;
EXPORT catalog TO 'out/catalog_after_merge.csv';
CHECK;
