@AbapCatalog.viewEnhancementCategory: [#NONE]
@AccessControl.authorizationCheck: #NOT_REQUIRED
@EndUserText.label: 'ERPL APE source without change capture'
@Analytics.dataExtraction.enabled: true
define view entity ZERPL_APE_EMPTY
  as select from zerpl_ape_t
{
  key rid   as Rid,
      descr as Descr
}
