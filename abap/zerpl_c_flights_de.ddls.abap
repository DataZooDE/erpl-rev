@AccessControl.authorizationCheck: #NOT_REQUIRED
@EndUserText.label: 'ERPL join test CDS: flights from Germany'
define view entity ZERPL_C_FLIGHTS_DE
  as select from sflight as f
    inner join   spfli   as c on  c.carrid = f.carrid
                              and c.connid = f.connid
{
  key f.carrid    as Carrid,
  key f.connid    as Connid,
  key f.fldate    as Fldate,
      f.seatsocc  as Seatsocc,
      c.countryfr as Countryfr
}
where c.countryfr = 'DE'
