import { useEffect, useMemo } from 'react';
import { useFrame, useThree } from '@react-three/fiber';
import * as THREE from 'three';
import { EffectComposer } from 'three/examples/jsm/postprocessing/EffectComposer.js';
import { OutputPass } from 'three/examples/jsm/postprocessing/OutputPass.js';
import { Pass } from 'three/examples/jsm/postprocessing/Pass.js';
import { RenderPass } from 'three/examples/jsm/postprocessing/RenderPass.js';
import { ShaderPass } from 'three/examples/jsm/postprocessing/ShaderPass.js';

import { VIEWPORT_COLORS } from '../styles/tokens';

/** Group whose solid meshes (robots, Scene objects, tools) are outlined. */
export const OUTLINED_CONTENT_NAME = 'viewer-frame-content';

/** Edge look: thin core line plus a short soft glow. */
const OUTLINE_STRENGTH = 0;
const OUTLINE_GLOW = 0.25;
const OUTLINE_GLOW_RADIUS_PX = 1;

/** Solid, opaque surfaces only: collision wireframes, ghosts and previews
 * (transparent or wireframe), helpers with invisible materials (the
 * transform gizmo's picking plane) and points are not outlined. */
function outlineable(object: THREE.Object3D): boolean {
  const mesh = object as THREE.Mesh;
  if (!mesh.isMesh) return false;
  const materials = Array.isArray(mesh.material) ? mesh.material : [mesh.material];
  return materials.some((material) => (
    material.visible
    && !material.transparent
    && material.depthTest
    && !(material as THREE.MeshBasicMaterial).wireframe
  ));
}

/**
 * The component a mesh belongs to: a robot link resolves to its model
 * instance (the whole robot, the gripper…), a Scene object to its Scene
 * resource. Everything under one component shares one outline.
 */
function componentKey(
  object: THREE.Object3D,
  content: THREE.Object3D,
  componentByLink: ReadonlyMap<string, string>,
): string {
  for (let node: THREE.Object3D | null = object; node !== null && node !== content; node = node.parent) {
    const name = node.name;
    const link = name.startsWith('link:') ? name.slice(5)
      : name.startsWith('measured:') ? name.slice(9)
        : null;
    if (link !== null) return `model:${componentByLink.get(link) ?? link}`;
    if (name.startsWith('scene:')) return `scene:${name.slice(6)}`;
    if (name.startsWith('observed-scene:')) return `scene:${name.slice(15)}`;
  }
  return `mesh:${object.uuid}`;
}

function insideOf(object: THREE.Object3D, ancestor: THREE.Object3D): boolean {
  for (let node: THREE.Object3D | null = object; node !== null; node = node.parent) {
    if (node === ancestor) return true;
  }
  return false;
}

/** Draws each outlined component in one flat ID colour (0 = background). */
export class ComponentIdPass extends Pass {
  /** When set, render only the named, authoritative resources. Everything
   * else, including the occupancy map, must leave this depth buffer empty. */
  targetObjectIds?: ReadonlySet<string>;
  readonly target: THREE.WebGLRenderTarget;
  private readonly scene: THREE.Scene;
  camera: THREE.Camera;
  componentByLink: ReadonlyMap<string, string> = new Map();
  private readonly ids = new Map<string, number>();
  private readonly materials = new Map<string, THREE.MeshBasicMaterial>();
  private readonly clearColor = new THREE.Color();

  constructor(scene: THREE.Scene, camera: THREE.Camera) {
    super();
    this.scene = scene;
    this.camera = camera;
    this.needsSwap = false;
    this.target = new THREE.WebGLRenderTarget(1, 1, {
      minFilter: THREE.NearestFilter,
      magFilter: THREE.NearestFilter,
      type: THREE.UnsignedByteType,
    });
  }

  setSize(width: number, height: number) {
    this.target.setSize(width, height);
  }

  private material(id: number, side: THREE.Side): THREE.MeshBasicMaterial {
    const key = `${id}:${side}`;
    let material = this.materials.get(key);
    if (material === undefined) {
      // Exact bytes in the target: linear colour, no tone mapping.
      material = new THREE.MeshBasicMaterial({ side, toneMapped: false });
      material.color.setRGB(
        (id & 0xff) / 255,
        ((id >> 8) & 0xff) / 255,
        ((id >> 16) & 0xff) / 255,
        THREE.LinearSRGBColorSpace,
      );
      this.materials.set(key, material);
    }
    return material;
  }

  render(renderer: THREE.WebGLRenderer) {
    const targets = this.targetObjectIds;
    const content = this.scene.getObjectByName(OUTLINED_CONTENT_NAME);
    const owner = targets ? content?.children.find(node => node.name === 'owner-logical-scene') : undefined;
    // IDs need only be unique within this frame. Perception replaces the
    // observed resources on every observation, so do not retain their names.
    if (targets) this.ids.clear();
    const swapped: Array<[THREE.Mesh, THREE.Material | THREE.Material[]]> = [];
    const hidden: THREE.Object3D[] = [];
    this.scene.traverseVisible((object) => {
      const drawable = (object as THREE.Mesh).isMesh
        || (object as THREE.Points).isPoints
        || (object as THREE.Line).isLine
        || (object as THREE.Sprite).isSprite;
      if (!drawable) return;
      const mesh = object as THREE.Mesh;
      let key: string | undefined;
      if (targets) {
        // Only direct Scene resource groups own an ID. Mesh assets may
        // contain arbitrarily named descendants. Exclude axes and gizmos.
        let group = object.parent;
        while (group && group.parent !== owner) group = group.parent;
        if (!mesh.isMesh || !group?.name.startsWith('scene:') || !targets.has(group.name.slice(6))) {
          hidden.push(object);
          return;
        }
        key = group.name;
      } else {
        if (!outlineable(object)) {
          hidden.push(object);
          return;
        }
        // Opaque things outside the content still occlude, as background.
        if (content !== undefined && insideOf(mesh, content))
          key = componentKey(mesh, content, this.componentByLink);
      }
      let id = 0;
      if (key !== undefined) {
        id = this.ids.get(key) ?? this.ids.size + 1;
        this.ids.set(key, id);
      }
      const side = (Array.isArray(mesh.material) ? mesh.material[0] : mesh.material).side;
      swapped.push([mesh, mesh.material]);
      mesh.material = this.material(id, side);
    });
    for (const object of hidden) object.visible = false;
    const background = this.scene.background;
    const clearAlpha = renderer.getClearAlpha();
    renderer.getClearColor(this.clearColor);
    try {
      this.scene.background = null;
      renderer.setClearColor(0x000000, 1);
      renderer.setRenderTarget(this.target);
      renderer.clear();
      renderer.render(this.scene, this.camera);
    } finally {
      this.scene.background = background;
      renderer.setClearColor(this.clearColor, clearAlpha);
      for (const [mesh, material] of swapped) mesh.material = material;
      for (const object of hidden) object.visible = true;
    }
  }

  dispose() {
    this.target.dispose();
    for (const material of this.materials.values()) material.dispose();
    this.materials.clear();
  }
}

/** Marks pixels whose component ID differs from a neighbour's: a thin core
 * line on the component side, plus a short glow on both sides. */
const EDGE_SHADER = {
  uniforms: {
    tDiffuse: { value: null as THREE.Texture | null },
    tId: { value: null as THREE.Texture | null },
    texel: { value: new THREE.Vector2(1, 1) },
    color: { value: new THREE.Color(VIEWPORT_COLORS.outline) },
    targetOnly: { value: false },
    strength: { value: OUTLINE_STRENGTH },
    glow: { value: OUTLINE_GLOW },
  },
  vertexShader: /* glsl */ `
    varying vec2 vUv;
    void main() {
      vUv = uv;
      gl_Position = projectionMatrix * modelViewMatrix * vec4(position, 1.0);
    }`,
  fragmentShader: /* glsl */ `
    uniform sampler2D tDiffuse;
    uniform sampler2D tId;
    uniform vec2 texel;
    uniform vec3 color;
    uniform bool targetOnly;
    uniform float strength;
    uniform float glow;
    varying vec2 vUv;
    const float RADIUS = ${OUTLINE_GLOW_RADIUS_PX.toFixed(1)};

    bool differs(vec3 a, vec2 offset) {
      vec3 b = texture2D(tId, vUv + offset * texel).rgb;
      return any(greaterThan(abs(a - b), vec3(0.5 / 255.0)));
    }

    void main() {
      vec4 base = texture2D(tDiffuse, vUv);
      vec3 id = texture2D(tId, vUv).rgb;
      bool component = any(greaterThan(id, vec3(0.5 / 255.0)));
      bool boundary = (component || targetOnly)
          && (differs(id, vec2(1.0, 0.0)) || differs(id, vec2(-1.0, 0.0))
              || differs(id, vec2(0.0, 1.0)) || differs(id, vec2(0.0, -1.0)));
      // A pink inner line and a dark outer keyline remain legible on
      // bright map voxels, selected objects and dark backgrounds alike.
      if (targetOnly) {
        vec3 line = component ? color : base.rgb * 0.18;
        gl_FragColor = boundary ? vec4(line, base.a) : base;
        return;
      }
      float core = boundary ? 1.0 : 0.0;
      // Glow: distance to the nearest boundary within RADIUS, both sides.
      float nearest = RADIUS + 1.0;
      for (float r = 1.0; r <= RADIUS; r += 1.0) {
        if (differs(id, vec2(r, 0.0)) || differs(id, vec2(-r, 0.0))
            || differs(id, vec2(0.0, r)) || differs(id, vec2(0.0, -r))
            || differs(id, vec2(r, r) * 0.7071) || differs(id, vec2(-r, r) * 0.7071)
            || differs(id, vec2(r, -r) * 0.7071) || differs(id, vec2(-r, -r) * 0.7071)) {
          nearest = r;
          break;
        }
      }
      float halo = nearest <= RADIUS ? glow * (1.0 - (nearest - 1.0) / RADIUS) : 0.0;
      float edge = max(core * strength, halo);
      gl_FragColor = vec4(base.rgb + color * edge, base.a);
    }`,
};

/** One composer owns the frame. The optional visible surfaces and the
 * independently visible Program targets each need their own depth mask. */
export function SceneOutline({
  multisample,
  componentByLink,
  outlineVisible,
  targetObjectIds,
}: {
  multisample: boolean;
  componentByLink: ReadonlyMap<string, string>;
  outlineVisible: boolean;
  targetObjectIds?: ReadonlySet<string>;
}) {
  const gl = useThree((state) => state.gl);
  const scene = useThree((state) => state.scene);
  const camera = useThree((state) => state.camera);
  const size = useThree((state) => state.size);
  const invalidate = useThree((state) => state.invalidate);
  const hasTargets = !!targetObjectIds?.size;

  const pipeline = useMemo(() => {
    const target = new THREE.WebGLRenderTarget(1, 1, {
      type: THREE.HalfFloatType,
      samples: multisample ? 4 : 0,
    });
    const composer = new EffectComposer(gl, target);
    const render = new RenderPass(scene, camera);
    composer.addPass(render);
    const layers: Array<{ ids: ComponentIdPass; edges: ShaderPass; targetOnly: boolean }> = [];
    function addLayer(targetOnly: boolean) {
      const ids = new ComponentIdPass(scene, camera);
      const edges = new ShaderPass(EDGE_SHADER);
      edges.uniforms.tId.value = ids.target.texture;
      if (targetOnly) {
        edges.uniforms.targetOnly.value = true;
        edges.uniforms.color.value.set(VIEWPORT_COLORS.objectTarget);
      }
      composer.addPass(ids);
      composer.addPass(edges);
      layers.push({ ids, edges, targetOnly });
    }
    if (outlineVisible) addLayer(false);
    if (hasTargets) addLayer(true);
    const output = new OutputPass();
    composer.addPass(output);
    return { composer, render, layers, output };
    // The camera is refreshed per frame; changing target IDs reuses the mask.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [gl, scene, multisample, outlineVisible, hasTargets]);

  useEffect(() => {
    const ratio = gl.getPixelRatio();
    pipeline.composer.setPixelRatio(ratio);
    pipeline.composer.setSize(size.width, size.height);
    for (const { edges } of pipeline.layers) {
      edges.uniforms.texel.value.set(
        1 / Math.max(1, Math.round(size.width * ratio)),
        1 / Math.max(1, Math.round(size.height * ratio)),
      );
    }
    invalidate();
  }, [gl, invalidate, pipeline, size.height, size.width]);

  useEffect(() => { invalidate(); }, [componentByLink, targetObjectIds, invalidate]);

  useEffect(() => {
    invalidate();
    return () => {
      for (const { ids, edges } of pipeline.layers) {
        ids.dispose();
        edges.dispose();
      }
      pipeline.output.dispose();
      pipeline.composer.dispose();
      invalidate();
    };
  }, [invalidate, pipeline]);

  useFrame(() => {
    pipeline.render.camera = camera;
    for (const { ids, targetOnly } of pipeline.layers) {
      ids.camera = camera;
      ids.componentByLink = componentByLink;
      ids.targetObjectIds = targetOnly ? targetObjectIds : undefined;
    }
    pipeline.composer.render();
  }, 1);

  return null;
}
