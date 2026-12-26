@EndUserText.label : 'erpl-rev APE fixture (seven rows, with CDC)'
@AbapCatalog.enhancement.category : #NOT_EXTENSIBLE
@AbapCatalog.tableCategory : #TRANSPARENT
@AbapCatalog.deliveryClass : #A
@AbapCatalog.dataMaintenance : #RESTRICTED
define table zerpl_ape_t {

  key mandt : mandt not null;
  key rid   : abap.char(10) not null;
  descr     : abap.char(40);
  @Semantics.amount.currencyCode : 'zerpl_ape_t.waers'
  amount    : s_price;
  waers     : abap.cuky;
  qty       : abap.int4;
  rev       : abap.int4;

}
