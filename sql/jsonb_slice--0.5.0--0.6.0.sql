\echo Use "ALTER EXTENSION jsonb_slice UPDATE TO '0.6.0'" to load this file. \quit

COMMENT ON EXTENSION jsonb_slice IS
'Study partial reads of large jsonb values; 0.6.0 reuses one TOAST scan per lookup';
