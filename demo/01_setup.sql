-- The working catalog: a table, loaded from CSV and committed on main.
CREATE TABLE catalog (sku INTEGER PRIMARY KEY, name TEXT NOT NULL, price INTEGER, in_stock BOOLEAN);
IMPORT 'catalog.csv' INTO catalog;
SELECT * FROM catalog;
COMMIT 'initial catalog';
