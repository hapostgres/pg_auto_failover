-- Copyright (c) Microsoft Corporation. All rights reserved.
-- Licensed under the PostgreSQL License.
--
-- Regression tests for pgautofailover.register_node() when the desired node
-- id is already in use on this monitor.
--
-- `pg_autoctl enable monitor` registers a node again with the node id found in
-- its local state file. When the node comes from another monitor (issue
-- #1159), that node id might already belong to an unrelated node here: the
-- monitor must then assign a new node id rather than fail on node_pkey.

\x on

SELECT pgautofailover.create_formation('nid_a', 'pgsql', 'postgres', true, 0);
SELECT pgautofailover.create_formation('nid_b', 'pgsql', 'postgres', true, 0);

-- the node that is already registered on this monitor
SELECT assigned_node_id AS na
  FROM pgautofailover.register_node('nid_a', 'nid_a1', 5432,
                                    'postgres', 'nid_a1', 1) \gset

-- a primary and its standby, both asking for a node id that is in use
SELECT assigned_node_id AS nb1
  FROM pgautofailover.register_node('nid_b', 'nid_b1', 5432,
                                    'postgres', 'nid_b1', 2,
                                    desired_node_id => :na,
                                    desired_group_id => 0,
                                    initial_group_role => 'single') \gset

SELECT assigned_node_id AS nb2, assigned_node_name AS nb2_name
  FROM pgautofailover.register_node('nid_b', 'nid_b2', 5432,
                                    'postgres', '', 2,
                                    desired_node_id => :na,
                                    desired_group_id => 0,
                                    initial_group_role => 'wait_standby') \gset

SELECT :nb1 > :na AS nb1_is_new,
       :nb2 > :nb1 AS nb2_is_new,
       :'nb2_name' = 'node_' || :nb2 AS nb2_name_matches;

  SELECT formationid, nodehost, goalstate, reportedstate,
         nodeid = :na AS is_na, nodeid = :nb1 AS is_nb1, nodeid = :nb2 AS is_nb2
    FROM pgautofailover.node
   WHERE formationid IN ('nid_a', 'nid_b')
ORDER BY nodeid;

-- a desired node id that is not in use is still honored
SELECT assigned_node_id
  FROM pgautofailover.register_node('nid_a', 'nid_a2', 5432,
                                    'postgres', 'nid_a2', 1,
                                    desired_node_id => 4242,
                                    desired_group_id => 0,
                                    initial_group_role => 'wait_standby');

-- and the next node id assigned from the sequence comes after it
SELECT assigned_node_id > 4242 AS after_desired_node_id
  FROM pgautofailover.register_node('nid_b', 'nid_b3', 5432,
                                    'postgres', 'nid_b3', 2);
