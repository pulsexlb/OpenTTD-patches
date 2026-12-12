#title[真实客流与票价系统]

px patch 为 OpenTTD 带来了更加真实的客流系统。在`旅客分配方式`不是`手动`的前提下开启`启用客票系统`后，旅客会依据时刻表选择班次、购买座位，并按行程时间与票价决定乘坐哪一趟车。

本补丁同时提供了公司、调度计划与单车三个层级的票价设定，以及用于查询线路班次的`车票查询`窗口。

本章分为以下几节：

- #link("./pass-flow-ticket/principle.html")[客票系统原理]：班次预测与择优、座位与出票、车票状态
- #link("./pass-flow-ticket/settings.html")[设置选项]：与客票系统相关的设置项
- #link("./pass-flow-ticket/query.html")[车票查询窗口]：查询条件、结果列表与分段详情
- #link("./pass-flow-ticket/fares.html")[设置票价]：三级票价、试算、模板与分账
