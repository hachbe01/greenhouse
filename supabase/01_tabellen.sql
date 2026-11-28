-- Smart Greenhouse: Tabellen und Zugriffsregeln (einmalig im Supabase SQL Editor ausführen)
create table climate (id bigint generated always as identity primary key,
  ts bigint not null, temp real, hum real, soil real, soil_raw int, tank int);
create table energy (id bigint generated always as identity primary key,
  ts bigint not null, irr_ma real, fan_w real, pump_w real, led_w real, ctrl_w real);
create table events (id bigint generated always as identity primary key,
  ts bigint not null, act text, "on" boolean, reason text);
create table alarms (id bigint generated always as identity primary key,
  ts bigint not null, level text, code text, msg text);

create index on climate(ts); create index on energy(ts);
create index on events(ts);  create index on alarms(ts);

-- ESP32 darf Zeilen hinzufügen, das Dashboard darf lesen; Ändern/Löschen nur im Supabase-Konto
do $$ declare t text; begin
  foreach t in array array['climate','energy','events','alarms'] loop
    execute format('alter table %I enable row level security', t);
    execute format('create policy "lesen" on %I for select to anon using (true)', t);
    execute format('create policy "schreiben" on %I for insert to anon with check (true)', t);
  end loop;
end $$;

-- Neuere Supabase-Projekte geben anon keine Tabellenrechte mehr automatisch:
grant usage on schema public to anon;
grant select, insert on climate, energy, events, alarms to anon;
grant usage, select on all sequences in schema public to anon;
