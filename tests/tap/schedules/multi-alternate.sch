# Multi-node alternate failover scenarios (~6 min)
multi_alternate
# guard_data_loss override end to end (--allow-data-loss).  Despite its name
# this spec does not reach the fast_forward state; multi_async does.
fast_forward
# #1168: primary failure while the primary is wait_primary
wait_primary_draining_deadlock
