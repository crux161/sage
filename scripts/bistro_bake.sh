#!/bin/sh

./build/sage_bistro_bake resources/benchmark/Bistro_v5_2/BistroExterior.fbx build/bistro_exterior.sagebistro --max-tex=512
./build/sage_bistro_bake resources/benchmark/Bistro_v5_2/BistroInterior.fbx build/bistro_interior.sagebistro --max-tex=512
./build/sage_pack --output build/bistro_exterior_phys.sagepack --collider-mesh colliders/bistro_exterior build/bistro_exterior.sagebistro
./build/sage_pack --output build/bistro_interior_phys.sagepack --collider-mesh colliders/bistro_interior build/bistro_interior.sagebistro
