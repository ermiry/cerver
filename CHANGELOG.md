We recommend to update every cerver that is a load balancer of the cerver protocol (`balancer_create ()`). The code of an application does not change, and it does not need to be built again. The HTTP cervers do not change.

## Fixed
- Load balancer: the route id of a connection that ended is not given to another one for one hour

## To update from the 2.0.15
- A slot of the routes of a balancer rests for one hour after its last generation: a connection is not routed while every slot is taken or rests
- Every change is in `incompatibilities.md`
