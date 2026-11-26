-- The supplier's new price list is loaded on a branch, not into the working catalog.
BRANCH supplier_dec;
CHECKOUT supplier_dec;
-- MODE REPLACE: the table becomes equal to the file (rows missing from it are deleted).
IMPORT 'supplier_december.csv' INTO catalog MODE REPLACE;
STATUS;
-- Review before committing: what exactly would change?
DIFF;
-- A sanity check of the new prices: nothing suspiciously cheap or expensive.
SELECT sku, name, price FROM catalog WHERE price < 2 OR price > 500;
COMMIT 'supplier price list, December';

-- Meanwhile the shop keeps editing the working catalog on main.
CHECKOUT main;
UPDATE catalog SET in_stock = FALSE WHERE sku = 1006;
UPDATE catalog SET name = 'Nut M6 (DIN 934)' WHERE sku = 1002;
COMMIT 'shop: anchor sold out, nut renamed';

-- Both branches changed since they split; compare them, then merge.
DIFF main supplier_dec;
MERGE supplier_dec;
-- The two sides touched different rows: everything merged automatically.
SELECT * FROM catalog;
LOG;
