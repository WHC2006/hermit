#ifndef ORDER_H
#define ORDER_H

/* Sum of prices in cents, with the 10% bulk discount applied when there
 * are more than three items. */
int compute_total(const int *prices, int n);

/* Number of items that cost more than limit cents. */
int count_expensive(const int *prices, int n, int limit);

#endif
