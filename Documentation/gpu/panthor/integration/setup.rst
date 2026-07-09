.. SPDX-License-Identifier: GPL-2.0 or MIT

===========================
drm/Panthor driver - Setup
===========================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-setup:

Local repository setup
=======================

The Panthor driver release is delivered on top of an Android branch.
E.g: `androidX-Y.Z`.

Refer to the `base-commit` of the release for the reference used from
the branch.

The release must be integrated in the platform specific Android Common
Kernel (ACK) source.

Arm does not provide platform specific support as part of the release.

* If the panthor release is a tarball or zip file:

.. code-block:: shell

	cd <ACK_SOURCE_ROOT>
	git checkout `<BASE_COMMIT>`
	git rm -rf .
	git clean -fxd

	# Tarball
	tar -xf <PANTHOR_RELEASE>.tar.gz
	# or Zipfile
	unzip <PANTHOR_RELEASE>.zip

	git add .
	git commit -m "<PANTHOR_RELEASE>"
	git checkout -b <PANTHOR_RELEASE_BRANCH>

* If the panthor release is a a git branch:

.. code-block:: shell

	git remote add <PANTHOR_RELEASE> <PANTHOR_RELEASE_URL>
	git fetch <PANTHOR_RELEASE>/<PANTHOR_RELEASE_BRANCH>
	.. git checkout -b <PANTHOR_RELEASE><PANTHOR_RELEASE_BRANCH>

Finally, merge the panthor release branch with the vendor branch:

.. code-block:: shell

	git checkout <VENDOR_BRANCH>
	git merge <PANTHOR_RELEASE_BRANCH>

.. note::

     The vendor branch must be based off the same `androidX-Y.Z` branch for the
     merge to be successful. The merge may require manual conflict resolution if
     the vendor branch has diverged from the `androidX-Y.Z` branch.
