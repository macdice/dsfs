-- Check query for crashes of pg_fuzz_workload.sh: returns true if every
-- table and database agrees with the latest ledger entry for it.  Problems
-- are reported as WARNINGs, which examples/check_postgres.sh also catches.
create function pg_temp.check_ledger() returns boolean language plpgsql as $$
declare
	entry record;
	actual bigint;
	ok boolean := true;
begin
	for entry in
		select distinct on (name) name, n, seq from ledger order by name, seq desc
	loop
		if entry.name like 'd%' then
			actual := case when exists (select from pg_database
										where datname = entry.name)
					  then 1 else -1 end;
		elsif to_regclass(entry.name) is null then
			actual := -1;
		else
			execute format('select count(*) from %I', entry.name) into actual;
		end if;
		if entry.name like 'd%' and entry.n = 0 then
			continue;	-- CREATE/DROP DATABASE was in progress
		end if;
		if actual <> entry.n then
			raise warning 'ledger says % has % (seq %), but found %',
				entry.name, entry.n, entry.seq, actual;
			ok := false;
		end if;
	end loop;
	return ok;
end;
$$;
select pg_temp.check_ledger()
