-- Smart Greenhouse: Auswertungs-Funktionen für das Dashboard
-- Im Supabase SQL Editor einfügen und auf "Run" klicken (einmalig, nach den Tabellen).

-- Verlauf, gemittelt auf Zeitfenster (für die Diagramme)
create or replace function gh_history(p_from bigint, p_to bigint, p_bucket bigint)
returns json language sql stable as $$
  select json_build_object(
    'climate', coalesce((select json_agg(x order by x.ts) from (
        select (ts / p_bucket) * p_bucket as ts, avg(temp) as temp, avg(hum) as hum, avg(soil) as soil,
               avg(soil_raw) as soil_raw, min(tank) as tank
        from climate where ts >= p_from and ts < p_to group by 1) x), '[]'::json),
    'energy', coalesce((select json_agg(x order by x.ts) from (
        select (ts / p_bucket) * p_bucket as ts, avg(irr_ma) as irr_ma, avg(fan_w) as fan_w, avg(pump_w) as pump_w,
               avg(led_w) as led_w, avg(ctrl_w) as ctrl_w
        from energy where ts >= p_from and ts < p_to group by 1) x), '[]'::json),
    'events', coalesce((select json_agg(x order by x.ts) from (
        select ts, act, "on", reason from events where ts >= p_from and ts < p_to) x), '[]'::json),
    'alarms', coalesce((select json_agg(x) from (
        select ts, level, code, msg from alarms where ts >= p_from and ts < p_to order by ts desc limit 50) x), '[]'::json)
  );
$$;

-- Tageswerte (Energie je Verbraucher, Klima, Alarme) in deutscher Zeit
create or replace function gh_daily(p_from bigint, p_to bigint)
returns json language sql stable as $$
  with en as (
    select (to_timestamp(ts / 1000.0) at time zone 'Europe/Berlin')::date as d,
           lead(ts) over (order by ts) - ts as dt, fan_w, pump_w, led_w, ctrl_w, irr_ma
    from energy where ts >= p_from and ts < p_to),
  en2 as (
    select d, case when dt is null then 30000 when dt <= 0 or dt > 90000 then 0 else dt end as dt,
           fan_w, pump_w, led_w, ctrl_w, irr_ma from en),
  ed as (
    select d, sum(dt) / 3600000.0 as hours,
           sum(coalesce(fan_w, 0) * dt) / 3600000.0 as fan, sum(coalesce(pump_w, 0) * dt) / 3600000.0 as pump,
           sum(coalesce(led_w, 0) * dt) / 3600000.0 as led, sum(coalesce(ctrl_w, 0) * dt) / 3600000.0 as ctrl,
           max(irr_ma) as irr_max
    from en2 group by d),
  cd as (
    select (to_timestamp(ts / 1000.0) at time zone 'Europe/Berlin')::date as d,
           min(temp) as tmin, max(temp) as tmax, avg(temp) as tavg, avg(soil) as savg
    from climate where ts >= p_from and ts < p_to group by 1),
  al as (
    select d, json_object_agg(level, n) as a from (
      select (to_timestamp(ts / 1000.0) at time zone 'Europe/Berlin')::date as d, level, count(*) as n
      from alarms where ts >= p_from and ts < p_to group by 1, 2) z group by d),
  dd as (select d from ed union select d from cd)
  select coalesce(json_agg(json_build_object(
      'date', to_char(dd.d, 'YYYY-MM-DD'), 'hours', coalesce(ed.hours, 0),
      'fan', ed.fan, 'pump', ed.pump, 'led', ed.led, 'ctrl', ed.ctrl, 'irr_max', ed.irr_max,
      'temp_min', cd.tmin, 'temp_max', cd.tmax, 'temp_avg', cd.tavg, 'soil_avg', cd.savg,
      'alarms', coalesce(al.a, '{}'::json)) order by dd.d), '[]'::json)
  from dd left join ed on ed.d = dd.d left join cd on cd.d = dd.d left join al on al.d = dd.d;
$$;

grant execute on function gh_history(bigint, bigint, bigint) to anon;
grant execute on function gh_daily(bigint, bigint) to anon;
