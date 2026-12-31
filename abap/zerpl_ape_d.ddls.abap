@AbapCatalog.viewEnhancementCategory: [#NONE]
@AccessControl.authorizationCheck: #NOT_REQUIRED
@EndUserText.label: 'ERPL APE source (with change capture)'
@Analytics.dataExtraction.enabled: true
@Analytics.dataExtraction.delta.changeDataCapture.automatic: true
define view entity ZERPL_APE_D
  as select from zerpl_ape_t
{
  key rid    as Rid,
      descr  as Descr,
      @Semantics.amount.currencyCode: 'Waers'
      amount as Amount,
      waers  as Waers,
      qty    as Qty,
      rev    as Rev
}
